#include "searchsuggestions.h"

#include <QDate>
#include <QDir>
#include <QJsonArray>
#include <QJsonDocument>
#include <QJsonObject>
#include <QLocale>
#include <QSet>
#include <QSettings>
#include <QUrl>

#include <algorithm>
#include <tuple>
#include <utility>

#include "indexreader.h"
#include "peoplecontroller.h"
#include "regions.h"
#include "searchcontroller.h"
#include "translator.h"

namespace chitra {

namespace {

constexpr QLatin1String kRecentsKey("search/recents");

// settings.ini's recent searches are read and written on this one thread, in order, by every shelf and by Backend
// when it forgets them without one: a shelf made after they were removed reads them after that.
QThreadPool &settingsPool() {
    struct One : QThreadPool {
        One() {
            setMaxThreadCount(1);
            setExpiryTimeout(1000);
        }
    };
    static One pool;
    return pool;
}

QString thumbUrl(const QString &key) {
    return key.isEmpty() ? QString() : QStringLiteral("image://chitra/thumb/") + QString::fromUtf8(QUrl::toPercentEncoding(key));
}

// An entry of a list with its group's picture.
QVariantMap withCover(QVariantMap entry, const query::Shelf::Group &group) {
    entry.insert(QStringLiteral("cover"), thumbUrl(group.cover));
    entry.insert(QStringLiteral("focusX"), focusPoint(group.focusX));
    entry.insert(QStringLiteral("focusY"), focusPoint(group.focusY));
    return entry;
}

QDate dateOf(int localDay) {
    return QDate(localDay / 10000, localDay / 100 % 100, localDay % 100);
}

int localDay(const QDate &date) {
    return date.year() * 10000 + date.month() * 100 + date.day();
}

bool same(const QVector<SearchChip> &a, const QVector<SearchChip> &b) {
    return std::equal(a.cbegin(), a.cend(), b.cbegin(), b.cend(), [](const SearchChip &x, const SearchChip &y) { return x.sameAs(y); });
}

bool sameQuery(const SearchQuery &a, const SearchQuery &b) {
    return a.text == b.text && same(a.chips, b.chips);
}

// Whether their tiles say the same, as for someone opened in People and their name typed: one is enough.
bool readsSame(const SearchQuery &a, const SearchQuery &b) {
    return fold(a.text) == fold(b.text)
        && std::equal(a.chips.cbegin(), a.chips.cend(), b.chips.cbegin(), b.chips.cend(),
                      [](const SearchChip &x, const SearchChip &y) { return x.kind == y.kind && x.label == y.label; });
}

bool has(const QVector<SearchChip> &chips, SearchChip::Kind kind) {
    return std::any_of(chips.cbegin(), chips.cend(), [kind](const SearchChip &chip) { return chip.kind == kind; });
}

QJsonObject chipJson(const SearchChip &chip) {
    QJsonObject json{{QStringLiteral("kind"), int(chip.kind)}, {QStringLiteral("label"), chip.label}, {QStringLiteral("typed"), chip.typed},
            {QStringLiteral("names"), QJsonArray::fromStringList(chip.names)}, {QStringLiteral("firstDay"), chip.firstDay},
            {QStringLiteral("lastDay"), chip.lastDay}, {QStringLiteral("id"), chip.id}};
    if (chip.isNearTown()) { // with where it is, as no photo is named after it
        json.insert(QStringLiteral("lat"), chip.near.lat);
        json.insert(QStringLiteral("lon"), chip.near.lon);
        json.insert(QStringLiteral("reachKm"), chip.near.reachKm);
    }
    return json;
}

SearchChip chipOf(const QJsonObject &json) {
    QStringList names;
    for (const QJsonValue &name : json.value(QStringLiteral("names")).toArray())
        names << name.toString();
    const MapTown near{{}, json.value(QStringLiteral("lat")).toDouble(), json.value(QStringLiteral("lon")).toDouble(),
                       json.value(QStringLiteral("reachKm")).toDouble()};
    if (json.value(QStringLiteral("id")).toInt() == SearchChip::kNearTown && !names.isEmpty()) {
        SearchChip chip = nearTownChip({names.first(), near.lat, near.lon, near.reachKm}, {}); // named in the language of now
        chip.typed = json.value(QStringLiteral("typed")).toString();
        return chip;
    }
    return {SearchChip::Kind(std::clamp(json.value(QStringLiteral("kind")).toInt(), int(SearchChip::Person), int(SearchChip::Camera))),
            json.value(QStringLiteral("label")).toString(), json.value(QStringLiteral("typed")).toString(), names,
            json.value(QStringLiteral("firstDay")).toInt(), json.value(QStringLiteral("lastDay")).toInt(), json.value(QStringLiteral("id")).toInt()};
}

} // namespace

SearchSuggestions::SearchSuggestions(const IndexQuestion::Paths &paths, QObject *parent) : QObject(parent), m_paths(paths) {
    m_pool.setMaxThreadCount(1);
    m_pool.setExpiryTimeout(1000);
    loadRecents();
}

SearchSuggestions::~SearchSuggestions() {
    ++m_generation;
    m_pool.waitForDone();
    settingsPool().waitForDone(); // what still comes back to this, and what it saves
}

void SearchSuggestions::setActive(bool active) {
    if (std::exchange(m_active, active) == active)
        return;
    emit activeChanged();
    if (m_active && publishRecents())
        emit recentsChanged();
    if (!m_active) {
        stopCount(); // counted again when it opens: the lists are still old
        return;
    }
    // SearchController reads the names again now, should the catalog have changed: the lists wait for them, or a new
    // place would come after the others, under the pointer. Until then the old lists stay.
    m_waitsForNames = m_namesOld;
    if (m_outdated || m_old)
        startCount();
    else
        findTowns();
}

void SearchSuggestions::setChips(QVector<SearchChip> chips) {
    // It ranks, as the description does, and leaves no photo out.
    chips.removeIf([](const SearchChip &chip) { return chip.kind == SearchChip::Similar; });
    if (same(chips, m_chips))
        return;
    m_chips = std::move(chips);
    findChosenFace();
    refresh();
    findTowns(); // none once a place is chosen
}

void SearchSuggestions::setLibrary(Library library) {
    if (std::exchange(m_library, library) == library)
        return;
    m_unchosen.reset();
    m_order.reset();
    // A recent search's picture may be in the other library: none shows until a count has checked them.
    m_libraryCovers.clear();
    if (std::any_of(m_recents.cbegin(), m_recents.cend(), [](const Recent &recent) { return !recent.cover.isEmpty(); }))
        emit recentsChanged();
    refresh();
}

void SearchSuggestions::setNamed(const QVector<NamedPerson> &named) {
    if (m_named == named)
        return;
    m_named = named;
    findChosenFace();
    rebuild();
    findTowns(); // whose guesses can be people
}

void SearchSuggestions::findChosenFace() {
    QString face;
    const auto last = std::find_if(m_chips.crbegin(), m_chips.crend(), [](const SearchChip &chip) { return chip.kind == SearchChip::Person; });
    if (last != m_chips.crend()) {
        // A chip has the names it stands for, or from People the person's id.
        for (const NamedPerson &person : std::as_const(m_named)) {
            if ((last->names.contains(person.name, Qt::CaseInsensitive) || last->names.contains(person.id))
                && !(face = FaceImageProvider::urlFor(person)).isEmpty())
                break;
        }
    }
    if (std::exchange(m_chosenFace, face) != face)
        emit chosenFaceChanged();
}

void SearchSuggestions::setNames(std::shared_ptr<const SearchNames> names) {
    m_names = std::move(names);
    m_namesOld = m_waitsForNames = false;
    if (m_counting)
        return; // its answer comes with them: the old lists stay whole until then
    rebuild();
    findTowns(); // of what was typed while they were read: the shelf offers only towns the field can read
    if (m_names && m_answer && !m_outdated)
        setReady(true); // the count was there first
}

void SearchSuggestions::indexChanged() {
    ++m_indexEpoch;
    outdate();
}

void SearchSuggestions::catalogChanged() {
    ++m_catalogEpoch;
    m_namesOld = m_names != nullptr; // places may have come or gone
    outdate();
}

// Nothing is counted, and nothing on screen changes: a sync brings batch after batch, and the shelf shows what it
// showed until it opens again (#738). A photo hidden or deleted meanwhile may be offered until then.
void SearchSuggestions::outdate() {
    m_unchosen.reset();
    m_old = true;
}

void SearchSuggestions::setReady(bool ready) {
    if (std::exchange(m_ready, ready) != ready)
        emit readyChanged();
}

void SearchSuggestions::refresh() {
    stopCount();
    m_outdated = true;
    setReady(false);
    startCount();
}

void SearchSuggestions::stopCount() {
    ++m_generation; // what still comes of it is for nothing, and what reads stops
    m_counting = false;
    m_townsCounting.reset();
    m_nearCounting = false;
}

// The timeline's bars for these days: months, but a run of more than a year without photos in one bar, and no more
// than kMaxBars of them, however far apart the first and last photo are (a camera's clock in 1970, or 9999).
QVector<SearchSuggestions::Bar> SearchSuggestions::barsOf(const std::map<int, query::Shelf::Group> &days) {
    constexpr int kLongestGap = 12; // months without photos, each a bar of its own
    std::map<int, qint64> months; // by yyyymm
    for (const auto &[day, group] : days) {
        if (day != 0)
            months[day / 100] += group.photos;
    }
    const auto monthBar = [](const QDate &first, qint64 photos) {
        return Bar{localDay(first), localDay(first.addDays(first.daysInMonth() - 1)), photos};
    };
    QVector<Bar> bars;
    for (const auto &[yyyymm, photos] : months) {
        const QDate month = dateOf(yyyymm * 100 + 1);
        if (!bars.isEmpty()) {
            QDate next = dateOf(bars.last().lastDay).addDays(1);
            const int empty = (month.year() - next.year()) * 12 + month.month() - next.month();
            if (empty > kLongestGap)
                bars << Bar{localDay(next), localDay(month.addDays(-1)), 0};
            else
                for (; next < month; next = next.addMonths(1))
                    bars << monthBar(next, 0);
        }
        bars << monthBar(month, photos);
    }
    if (bars.size() <= kMaxBars)
        return bars;
    // Too many to tell apart: so many neighbours in each.
    const qsizetype each = (bars.size() + kMaxBars - 1) / kMaxBars;
    QVector<Bar> joined;
    for (qsizetype i = 0; i < bars.size(); i += each) {
        Bar bar{bars[i].firstDay, 0, 0};
        for (qsizetype j = i; j < std::min(bars.size(), i + each); ++j) {
            bar.lastDay = bars[j].lastDay;
            bar.photos += bars[j].photos;
        }
        joined << bar;
    }
    return joined;
}

std::shared_ptr<SearchSuggestions::Answer> SearchSuggestions::count(const QVector<SearchChip> &chips, Library library,
                                                                    const IndexQuestion::Paths &paths,
                                                                    const std::function<bool()> &stop, QString *error) {
    auto answer = std::make_shared<Answer>();
    const query::Filters filters = SearchController::filtersFor(chips, library);
    const query::IndexSearch wanted = SearchController::lookedFor(chips);
    const bool needsIndex = !wanted.people.isEmpty() || !wanted.words.isEmpty();
    IndexReader index(paths.dataDir);
    index.setStop(stop);
    const bool indexed = !paths.sampleLibrary && index.open(!wanted.words.isEmpty());
    // Without the index, people can't be counted, nor their photos found; the rest of the chips can, and the
    // places and dates of those photos are offered without numbers.
    const bool guessed = needsIndex && !indexed && wanted.words.isEmpty();
    const bool places = !has(chips, SearchChip::Place);
    query::Catalog catalog(paths.dataDir, paths.cacheDir);
    if (guessed && catalog.open(error)) {
        answer->all = catalog.shelf(filters, nullptr, {}, places ? query::ShelfPlaces::Regions : query::ShelfPlaces::None, false, stop, error);
        answer->guessed = true;
        if (error->isEmpty() && has(chips, SearchChip::Date)) {
            query::Filters undated = filters;
            undated.from = undated.to = QDate();
            answer->undated = catalog.shelf(undated, nullptr, {}, query::ShelfPlaces::None, false, stop, error);
        } else {
            answer->undated = answer->all;
        }
    } else if ((indexed || !needsIndex) && catalog.open(error)) {
        answer->all = catalog.shelf(filters, indexed ? &index : nullptr, wanted, places ? query::ShelfPlaces::Regions : query::ShelfPlaces::None,
                                    indexed, stop, error);
        answer->counted = indexed && error->isEmpty();
        // The people can't be counted (an index of the text in photos, without faces): the rest can. Should it be
        // the chips' own people or words that fail, this fails too.
        if (!error->isEmpty() && indexed && !stop()) {
            error->clear();
            answer->all = catalog.shelf(filters, &index, wanted,
                                        places ? query::ShelfPlaces::Regions : query::ShelfPlaces::None, false, stop, error);
        }
        if (error->isEmpty() && has(chips, SearchChip::Date)) {
            query::Filters undated = filters;
            undated.from = undated.to = QDate();
            answer->undated = catalog.shelf(undated, indexed ? &index : nullptr, wanted, query::ShelfPlaces::None, false, stop, error);
        } else {
            answer->undated = answer->all;
        }
    }
    if (!stop() && (!error->isEmpty() || (needsIndex && !indexed && !guessed))) {
        *answer = {}; // nothing found then, as the search itself would find nothing
        if (error->isEmpty())
            *error = index.failure().message;
    }
    answer->bars = barsOf(answer->undated.days);
    return answer;
}

void SearchSuggestions::startCount() {
    if (!m_active || !m_recentsLoaded)
        return; // counted when it opens, or once the recent searches are here: their pictures are checked too
    if (m_chips.isEmpty() && m_unchosen) {
        take(m_unchosen);
        return;
    }
    m_counting = true;
    ++m_countsBegun;
    // The order of people and places is that of the whole library: counted too, the first time there are chips, and
    // again once the index has changed.
    const bool ordered = !m_chips.isEmpty() && (!m_order || m_orderEpoch != m_indexEpoch);
    QStringList covers;
    for (const Recent &recent : std::as_const(m_recents)) {
        if (!recent.cover.isEmpty())
            covers << recent.cover;
    }
    m_pool.start([this, generation = m_generation.load(), chips = m_chips, library = m_library, paths = m_paths, ordered,
                  epoch = m_indexEpoch, catalogEpoch = m_catalogEpoch, covers]() mutable {
        const auto stop = [this, generation] { return generation != m_generation; };
        if (stop())
            return;
        QString error;
        const std::shared_ptr<Answer> answer = count(chips, library, paths, stop, &error);
        if (error.isEmpty() && !answer->all.best.cover.isEmpty())
            covers << answer->all.best.cover; // to be one of theirs, and kept
        if (error.isEmpty() && !covers.isEmpty()) {
            // The recent searches' pictures, should one have been hidden or deleted since.
            query::Catalog catalog(paths.dataDir, paths.cacheDir);
            if (catalog.open(&error))
                answer->visibleCovers = catalog.visible(covers, Library::Both, &error);
            if (error.isEmpty())
                answer->libraryCovers = library == Library::Both ? answer->visibleCovers : catalog.visible(covers, library, &error);
            if (error.isEmpty())
                answer->checkedCovers = covers;
        }
        std::shared_ptr<const Answer> unchosen = chips.isEmpty() && error.isEmpty() ? answer : nullptr;
        if (ordered && error.isEmpty()) {
            QString failed;
            unchosen = count({}, library, paths, stop, &failed);
            if (!failed.isEmpty())
                unchosen.reset();
        }
        if (stop())
            return;
        QMetaObject::invokeMethod(this, [this, generation, answer, unchosen, error, epoch, catalogEpoch] {
            if (generation != m_generation)
                return;
            m_counting = false;
            if (!error.isEmpty())
                emit logged(QStringLiteral("Counting what to offer under the search field failed: %1").arg(error));
            // Of the catalog and the index now, unless they changed while it counted.
            const bool current = error.isEmpty() && catalogEpoch == m_catalogEpoch && epoch == m_indexEpoch;
            if (unchosen) {
                m_order = unchosen;
                m_orderEpoch = epoch;
                if (current)
                    m_unchosen = unchosen;
            }
            take(answer);
            m_old = !current; // counted again when it opens again
        }, Qt::QueuedConnection);
    });
}

void SearchSuggestions::take(std::shared_ptr<const Answer> answer) {
    m_answer = std::move(answer);
    m_outdated = m_old = false;
    // A recent search's picture that is hidden or deleted now goes; what was remembered since wasn't checked.
    bool covered = false;
    const auto update = [&](Recent &recent) {
        if (!recent.cover.isEmpty() && m_answer->checkedCovers.contains(recent.cover) && !m_answer->visibleCovers.contains(recent.cover)) {
            recent.cover.clear();
            recent.focusX = recent.focusY = -1;
            covered = true;
        }
        if (takeBestCover(recent)) {
            m_libraryCovers.insert(recent.cover); // counted in the library chosen
            covered = true;
        }
    };
    std::for_each(m_recents.begin(), m_recents.end(), update);
    if (covered)
        saveRecents();
    std::for_each(m_listed.begin(), m_listed.end(), update); // the same pictures, in their places
    // One in the other library is kept, and not shown.
    bool shown = false;
    for (const QString &key : m_answer->checkedCovers) {
        const bool here = m_answer->libraryCovers.contains(key);
        if (here != m_libraryCovers.contains(key)) {
            if (here)
                m_libraryCovers.insert(key);
            else
                m_libraryCovers.remove(key);
            shown = m_library != Library::Both;
        }
    }
    if (covered || shown)
        emit recentsChanged();
    rebuild();
    findTowns();
    // The places are named, or not at all: not one after the other under the pointer. Waiting for their new names,
    // the old lists stay as they are, and so does `ready`.
    if (!m_waitsForNames)
        setReady(m_names != nullptr);
}

const SearchSuggestions::Answer &SearchSuggestions::wholeAnswer() const {
    return m_chips.isEmpty() || !m_order ? *m_answer : *m_order;
}

QString SearchSuggestions::folded(const QString &text) const {
    return foldWords(text);
}

void SearchSuggestions::rebuild() {
    if (!m_answer || m_waitsForNames) // the lists as they were, until the names of the catalog now are here too
        return;
    const Answer &answer = *m_answer;
    const QLocale locale;

    // People.
    QVector<QStringList> chosen;
    for (const SearchChip &chip : std::as_const(m_chips)) {
        if (chip.kind == SearchChip::Person)
            chosen << chip.names;
    }
    const auto isChosen = [&](const QString &name) {
        return std::any_of(chosen.cbegin(), chosen.cend(), [&](const QStringList &names) { return names.contains(name, Qt::CaseInsensitive); });
    };
    struct Person {
        QString name;
        QString face;
        qint64 photos;
    };
    QVector<Person> people;
    QSet<QString> listed;
    for (const NamedPerson &person : std::as_const(m_named)) {
        // A chip from People has the person's id.
        if (person.pet || person.name.isEmpty() || isChosen(person.name) || isChosen(person.id) || listed.contains(person.name))
            continue;
        // Missing from what was counted: the index has no reference picture of them to go by.
        const auto counted = answer.all.people.constFind(person.name);
        const qint64 photos = !answer.counted || counted == answer.all.people.cend() ? -1 : counted->photos;
        if (photos == 0) // in none of them: a tile that would find nothing
            continue;
        if (photos < 0 && answer.counted && !chosen.isEmpty()) // not known to be in photos with the chosen
            continue;
        listed.insert(person.name);
        people.append({person.name, FaceImageProvider::urlFor(person), photos});
    }
    // In the order of the whole library, whatever the chips (Q63); but those in photos with the chosen, by those.
    const Answer &whole = wholeAnswer();
    const auto inWhole = [&](const QString &name) {
        const auto counted = whole.all.people.constFind(name);
        return !whole.counted || counted == whole.all.people.cend() ? -1 : counted->photos;
    };
    std::sort(people.begin(), people.end(), [&](const Person &a, const Person &b) {
        const qint64 x = chosen.isEmpty() ? inWhole(a.name) : a.photos, y = chosen.isEmpty() ? inWhole(b.name) : b.photos;
        return x != y ? x > y : a.name.localeAwareCompare(b.name) < 0;
    });
    QVariantList peopleList;
    for (const Person &person : std::as_const(people)) {
        peopleList << QVariantMap{{QStringLiteral("name"), person.name}, {QStringLiteral("face"), person.face},
                                  {QStringLiteral("photos"), person.photos},
                                  {QStringLiteral("together"), !chosen.isEmpty() && person.photos >= 0}};
    }

    // Places, by the names the field has for them.
    struct Place {
        int id;
        QString label;
        const query::Shelf::Group *group;
    };
    QVector<Place> places;
    if (m_names && !has(m_chips, SearchChip::Place)) {
        for (auto it = answer.all.regions.cbegin(); it != answer.all.regions.cend(); ++it) {
            const std::optional<SearchChip> chip = m_names->place(it.key());
            if (chip && it->photos > 0 && it->photos < answer.all.total)
                places.append({it.key(), chip->label, &*it});
        }
    }
    // In the order of the whole library, whatever the chips (Q63).
    const auto placeInWhole = [&](int id) { return whole.all.regions.value(id).photos; };
    std::sort(places.begin(), places.end(), [&](const Place &a, const Place &b) {
        const qint64 x = placeInWhole(a.id), y = placeInWhole(b.id);
        return x != y ? x > y : a.label.localeAwareCompare(b.label) < 0;
    });
    QVariantList placeList;
    for (const Place &place : std::as_const(places)) {
        placeList << withCover({{QStringLiteral("id"), place.id}, {QStringLiteral("label"), place.label},
                                {QStringLiteral("photos"), answer.guessed ? -1 : place.group->photos}}, *place.group);
    }

    // Years, newest first. The best photo of a year or month is that of one of its days.
    QVariantList yearList;
    if (!has(m_chips, SearchChip::Date)) {
        std::map<int, query::Shelf::Group> years;
        for (const auto &[day, group] : answer.all.days) {
            if (day != 0)
                years[day / 10000].add(group);
        }
        for (auto it = years.crbegin(); it != years.crend(); ++it) {
            const auto &[year, group] = *it;
            yearList << withCover({{QStringLiteral("year"), year}, {QStringLiteral("label"), locale.toString(QDate(year, 1, 1), QStringLiteral("yyyy"))},
                                   {QStringLiteral("firstDay"), year * 10000 + 101}, {QStringLiteral("lastDay"), year * 10000 + 1231},
                                   {QStringLiteral("photos"), answer.guessed ? -1 : group.photos}}, group);
        }
        if (yearList.size() == 1 && answer.all.days.cbegin()->first != 0)
            yearList.clear(); // every photo is in it: it narrows nothing
    }

    // Months, oldest first, and the whole library's span for the timeline, whatever the chips.
    QVariantList monthList, barList;
    std::map<int, query::Shelf::Group> months; // by yyyymm
    for (const auto &[day, group] : answer.undated.days) {
        if (day == 0)
            continue;
        months[day / 100].add(group);
    }
    int year = 0;
    for (const auto &[month, group] : months) {
        const QDate first = dateOf(month * 100 + 1);
        const bool firstOfYear = std::exchange(year, first.year()) != first.year();
        monthList << withCover({{QStringLiteral("firstDay"), localDay(first)},
                                {QStringLiteral("lastDay"), localDay(first.addDays(first.daysInMonth() - 1))},
                                {QStringLiteral("year"), first.year()}, {QStringLiteral("month"), first.month()},
                                {QStringLiteral("label"), firstOfYear ? Translator::formatYearMonth(locale, first)
                                                                      : locale.standaloneMonthName(first.month(), QLocale::ShortFormat)},
                                {QStringLiteral("photos"), answer.guessed ? -1 : group.photos}}, group);
    }
    for (const Bar &bar : whole.bars) {
        barList << QVariantMap{{QStringLiteral("firstDay"), bar.firstDay}, {QStringLiteral("lastDay"), bar.lastDay},
                               {QStringLiteral("photos"), bar.photos}};
    }

    const bool changes = peopleList != m_people || placeList != m_places || yearList != m_years || monthList != m_months
        || barList != m_bars;
    m_people = std::move(peopleList);
    m_places = std::move(placeList);
    m_years = std::move(yearList);
    m_months = std::move(monthList);
    m_bars = std::move(barList);
    rebuildDays(); // first: whoever hears of the lists finds them all of a piece
    if (changes)
        emit changed();
}

void SearchSuggestions::loadDays(int firstDay, int lastDay) {
    m_firstDay = firstDay;
    m_lastDay = lastDay;
    rebuildDays();
}

void SearchSuggestions::rebuildDays() {
    QVariantList list;
    if (m_answer && m_firstDay > 0) {
        const QLocale locale;
        const auto &days = m_answer->undated.days;
        int year = 0;
        for (auto it = days.lower_bound(m_firstDay); it != days.end() && it->first <= m_lastDay; ++it) {
            const QDate day = dateOf(it->first);
            const bool firstOfYear = std::exchange(year, day.year()) != day.year();
            list << withCover({{QStringLiteral("firstDay"), it->first}, {QStringLiteral("lastDay"), it->first},
                               {QStringLiteral("label"), locale.toString(it->first % 100)},
                               {QStringLiteral("name"), Translator::formatShortDay(locale, day, firstOfYear)},
                               {QStringLiteral("photos"), m_answer->guessed ? -1 : it->second.photos}}, it->second);
        }
    }
    if (list == m_days)
        return;
    m_days = std::move(list);
    emit daysChanged();
}

// The towns (#744): counted the first time something is typed for these chips, as there can be thousands.

query::Shelf SearchSuggestions::countPlaces(const QVector<SearchChip> &chips, const query::Filters &filters, query::ShelfPlaces places, bool guessed,
                                            const IndexQuestion::Paths &paths, const std::function<bool()> &stop, QString *error) {
    // As count() found the photos of the chips: without the people when it couldn't read the index.
    const query::IndexSearch wanted = guessed ? query::IndexSearch{} : SearchController::lookedFor(chips);
    const bool needsIndex = !wanted.people.isEmpty() || !wanted.words.isEmpty();
    IndexReader index(paths.dataDir);
    index.setStop(stop);
    const bool indexed = !paths.sampleLibrary && index.open(!wanted.words.isEmpty());
    if (needsIndex && !indexed) {
        *error = index.failure().message;
        return {};
    }
    query::Catalog catalog(paths.dataDir, paths.cacheDir);
    return catalog.open(error) ? catalog.shelf(filters, indexed ? &index : nullptr, wanted, places, false, stop, error) : query::Shelf();
}

std::vector<SearchSuggestions::Town> SearchSuggestions::countTowns(const QVector<SearchChip> &chips, Library library, bool guessed,
                                                                   qint64 total, const IndexQuestion::Paths &paths,
                                                                   const std::function<bool()> &stop, QString *error) {
    const query::Shelf mine = countPlaces(chips, SearchController::filtersFor(chips, library), query::ShelfPlaces::Towns, guessed, paths, stop, error);
    // In the order of the whole library, whatever the chips (Q63).
    query::Shelf whole = mine;
    if (error->isEmpty() && !chips.isEmpty()) { // only the numbers: it doesn't read how the photos look
        query::Catalog catalog(paths.dataDir, paths.cacheDir);
        if (catalog.open(error))
            whole = catalog.shelf(SearchController::filtersFor({}, library), nullptr, {}, query::ShelfPlaces::Towns, false, stop, error);
    }
    if (!error->isEmpty() || stop())
        return {};
    std::vector<Town> towns;
    for (auto it = mine.towns.cbegin(); it != mine.towns.cend(); ++it) {
        if (it->photos >= total) // narrows nothing
            continue;
        towns.push_back({it.key(), foldWords(it.key()), whole.towns.value(it.key()).photos, *it});
    }
    std::sort(towns.begin(), towns.end(), [](const Town &a, const Town &b) {
        return a.inWhole != b.inWhole ? a.inWhole > b.inWhole : a.name.localeAwareCompare(b.name) < 0;
    });
    return towns;
}

void SearchSuggestions::setTyped(const QString &typed) {
    if (std::exchange(m_typed, typed) == typed)
        return;
    emit typedChanged();
    findTowns();
}

QVariantMap SearchSuggestions::townTile(const Town &town) const {
    const std::optional<SearchChip> chip = m_names->town(town.name); // a town the field can read, by its label
    return !chip ? QVariantMap() : withCover({{QStringLiteral("id"), SearchChip::kTown}, {QStringLiteral("town"), town.name},
                                              {QStringLiteral("label"), chip->label},
                                              {QStringLiteral("photos"), m_townsOf->guessed ? -1 : town.group.photos}}, town.group);
}

// Those with photos of the chips, but not all of them; with a word that this one starts, or all for none.
QVariantList SearchSuggestions::findGroups(const QString &word) const {
    struct Found {
        qint64 inWhole;
        qsizetype members;
        QVariantMap tile;
    };
    std::vector<Found> found;
    for (const SearchNames::Group &group : m_names->groups()) {
        const std::optional<SearchChip> chip = m_names->place(group.region);
        if (!chip || std::none_of(group.names.cbegin(), group.names.cend(), [&](const QString &name) { return hasWordsStarting(foldWords(name), word); }))
            continue;
        const query::Shelf::Group photos = m_answer->all.photosOf(group.members);
        if (photos.photos > 0 && photos.photos < m_answer->all.total)
            found.push_back({wholeAnswer().all.photosOf(group.members).photos, group.members.size(),
                             withCover({{QStringLiteral("id"), group.region}, {QStringLiteral("label"), chip->label},
                                        {QStringLiteral("names"), group.names}, {QStringLiteral("photos"), m_answer->guessed ? -1 : photos.photos}}, photos)});
    }
    std::stable_sort(found.begin(), found.end(), [](const Found &a, const Found &b) {
        return std::tie(a.inWhole, a.members) > std::tie(b.inWhole, b.members); // the Americas before North America
    });
    QVariantList tiles;
    for (const Found &one : found)
        tiles << one.tile;
    return tiles;
}

QVariantList SearchSuggestions::findGuesses(const QString &word) const {
    struct Guess {
        int typos;
        QVariantMap tile;
    };
    std::vector<Guess> guesses;
    const auto consider = [&](const QStringList &keys, const char *kind, const auto &tileOf) {
        std::optional<NearWord> like;
        for (const QString &key : keys) {
            if (const std::optional<NearWord> one = nearWord(key, word); one && (!like || one->typos < like->typos))
                like = one;
        }
        QVariantMap tile = like ? tileOf() : QVariantMap();
        if (tile.isEmpty())
            return;
        tile.insert(QStringLiteral("kind"), QString::fromLatin1(kind));
        tile.insert(QStringLiteral("guess"), like->word);
        guesses.push_back({like->typos, tile});
    };
    // In the order the shelf has them.
    for (const QVariant &person : m_people)
        consider({foldWords(person.toMap().value(QStringLiteral("name")).toString())}, "person", [&] { return person.toMap(); });
    if (!has(m_chips, SearchChip::Place)) {
        for (const QVariant &place : m_places)
            consider({foldWords(place.toMap().value(QStringLiteral("label")).toString())}, "place", [&] { return place.toMap(); });
        for (const QVariant &group : findGroups({})) {
            QStringList keys;
            for (const QString &name : group.toMap().value(QStringLiteral("names")).toStringList())
                keys << foldWords(name);
            consider(keys, "place", [&] { return group.toMap(); });
        }
        for (const Town &town : m_towns)
            consider({town.words}, "place", [&] { return townTile(town); });
    }
    std::stable_sort(guesses.begin(), guesses.end(), [](const Guess &a, const Guess &b) { return a.typos < b.typos; });
    QVariantList tiles;
    for (size_t i = 0; i < std::min<size_t>(guesses.size(), kMaxGuesses); ++i)
        tiles << guesses[i].tile;
    return tiles;
}

void SearchSuggestions::findTowns() {
    QVariantList found, guesses;
    // As the shelf reads what is typed: "ott," is no town's, and picking one takes the words that found it.
    const QString word = foldWords(m_typed);
    const bool places = !has(m_chips, SearchChip::Place);
    if (m_answer && m_names && !word.isEmpty()) {
        if (places && m_townsOf != m_answer && m_townsCounting != m_answer && m_active && !m_outdated)
            startTownCount();
        if (places) {
            found = findGroups(word);
            const qsizetype most = found.size() + kMaxTowns;
            // Those of the last count until the next is here: the tiles stay put under the pointer.
            for (const Town &town : m_towns) {
                if (found.size() == most)
                    break;
                if (!hasWordsStarting(town.words, word))
                    continue;
                if (const QVariantMap tile = townTile(town); !tile.isEmpty())
                    found << tile;
            }
            if (m_townsOf && found.size() < most) { // not before those: they would push these along
                QVector<std::pair<SearchChip, QString>> near;
                for (const SearchChip &chip : m_names->near().starting(word, kMaxNearCounts))
                    near.append({chip, {}});
                if (!near.isEmpty()) // else the counts for what may be meant stay
                    findNearTowns(near, most, &found);
            }
        }
        // Once the towns are known. Something with a digit is a date or a camera, not a name misspelled.
        const auto inName = [](QChar c) { return c.isLetter() || c.isMark() || c == QLatin1Char(' ') || c == QLatin1Char('\''); };
        if ((!places || m_townsOf) && found.isEmpty() && std::all_of(word.cbegin(), word.cend(), inName) && typosAllowed(word.size()) > 0
            && !m_names->anyStarts(word)) {
            guesses = findGuesses(word);
            if (places && guesses.size() < kMaxGuesses)
                findNearTowns(m_names->near().nearly(word, query::kMaxNear), kMaxGuesses, &guesses);
        }
    }
    if (found != m_foundTowns || guesses != m_guesses) {
        m_foundTowns = found;
        m_guesses = guesses;
        emit townsChanged();
    }
}

// Towns that no photo is named after, but some were taken near (#894). As there can be tens of thousands, they are
// counted a few at a time, once for the chips, until enough can be shown. Each batch only adds tiles behind those there.
// Of a word that very many have, only the first kMaxNearCounts are tried.
void SearchSuggestions::findNearTowns(const QVector<std::pair<SearchChip, QString>> &towns, qsizetype most, QVariantList *found) {
    QVector<SearchChip> uncounted;
    for (const auto &[chip, guess] : towns) {
        if (found->size() == most)
            break;
        const NearCount *count = nullptr;
        for (const NearCount &one : m_near) {
            if (one.town.sameAs(chip))
                count = &one;
        }
        if ((!count || count->answer != m_answer) && uncounted.size() < query::kMaxNear)
            uncounted << chip;
        // One of other chips or another catalog until the next is here, as for the towns. None: near no photo of the
        // chips. All of them: it narrows nothing.
        if (!count || count->group.photos == 0 || count->group.photos >= count->answer->all.total)
            continue;
        QVariantMap tile = withCover({{QStringLiteral("id"), SearchChip::kNearTown}, {QStringLiteral("name"), chip.typed},
                                      {QStringLiteral("lat"), chip.near.lat}, {QStringLiteral("lon"), chip.near.lon}, {QStringLiteral("label"), chip.label},
                                      {QStringLiteral("photos"), count->answer->guessed ? -1 : count->group.photos}}, count->group);
        if (!guess.isEmpty()) {
            tile.insert(QStringLiteral("kind"), QStringLiteral("place"));
            tile.insert(QStringLiteral("guess"), guess);
        }
        *found << tile;
    }
    if (uncounted.isEmpty())
        m_near.removeIf([this](const NearCount &one) { return one.answer != m_answer; });
    else if (!m_nearCounting && m_nearFailed != m_answer && m_active && !m_outdated)
        startNearCount(uncounted);
}

void SearchSuggestions::startNearCount(const QVector<SearchChip> &towns) {
    m_nearCounting = true;
    m_pool.start([this, generation = m_generation.load(), towns, answer = m_answer, chips = m_chips, library = m_library, paths = m_paths] {
        const auto stop = [this, generation] { return generation != m_generation; };
        if (stop())
            return;
        QString error;
        query::Filters filters = SearchController::filtersFor(chips, library);
        for (const SearchChip &town : towns)
            filters.around << town.near;
        const QVector<query::Shelf::Group> groups = countPlaces(chips, filters, query::ShelfPlaces::Near, answer->guessed, paths, stop, &error).near;
        if (stop())
            return;
        QMetaObject::invokeMethod(this, [this, generation, towns, groups, answer, error] {
            if (generation != m_generation)
                return;
            m_nearCounting = false;
            if (!error.isEmpty())
                emit logged(QStringLiteral("Counting the photos near towns to offer under the search field failed: %1").arg(error));
            if (groups.size() != towns.size()) { // that, or a sample library, which has no index to ask; not again for every key
                m_nearFailed = answer;
                m_near.removeIf([&](const NearCount &one) { return one.answer != answer; }); // no other count will replace them
            } else if (answer == m_answer) {
                // Those of other chips stay until it is their turn.
                m_near.removeIf([&](const NearCount &one) {
                    return std::any_of(towns.cbegin(), towns.cend(), [&](const SearchChip &town) { return town.sameAs(one.town); });
                });
                for (qsizetype i = 0; i < towns.size(); ++i)
                    m_near.append({towns[i], groups[i], answer});
            }
            if (m_near.size() > kMaxNearCounts)
                m_near.remove(0, m_near.size() - kMaxNearCounts);
            findTowns(); // and what was typed since
        }, Qt::QueuedConnection);
    });
}

void SearchSuggestions::startTownCount() {
    m_townsCounting = m_answer;
    m_pool.start([this, generation = m_generation.load(), answer = m_answer, chips = m_chips, library = m_library, paths = m_paths] {
        const auto stop = [this, generation] { return generation != m_generation; };
        if (stop())
            return;
        QString error;
        std::vector<Town> towns = countTowns(chips, library, answer->guessed, answer->all.total, paths, stop, &error);
        if (stop())
            return;
        QMetaObject::invokeMethod(this, [this, generation, answer, towns = std::move(towns), error]() mutable {
            if (generation != m_generation || answer != m_answer)
                return;
            m_townsCounting.reset();
            if (!error.isEmpty()) // and none, not again for every key
                emit logged(QStringLiteral("Counting the towns to offer under the search field failed: %1").arg(error));
            m_towns = std::move(towns);
            m_townsOf = answer;
            findTowns();
        }, Qt::QueuedConnection);
    });
}

// Recent searches.

QVariantList SearchSuggestions::recents() const {
    const QLocale locale;
    QVariantList list;
    for (const Recent &recent : m_listed) {
        // As the bar has them: "and" between people, "or" between places, the groups in a list.
        QStringList people, places, parts, names;
        for (const SearchChip &chip : recent.query.chips) {
            names << chip.label;
            if (chip.kind == SearchChip::Person)
                people << chip.label;
            else if (chip.kind == SearchChip::Place)
                places << chip.label;
        }
        if (!people.isEmpty())
            parts << locale.createSeparatedList(people);
        if (!places.isEmpty()) {
            QString either = places.first();
            for (qsizetype i = 1; i < places.size(); ++i)
                either = tr("%1 or %2", "places in a recent search: photos from either").arg(either, places[i]);
            parts << either;
        }
        for (const SearchChip &chip : recent.query.chips) {
            if (chip.kind != SearchChip::Person && chip.kind != SearchChip::Place)
                parts << (chip.kind == SearchChip::Words ? QStringLiteral("“%1”").arg(chip.label) : chip.label);
        }
        if (!recent.query.text.isEmpty()) {
            parts << recent.query.text;
            names << recent.query.text;
        }
        query::Shelf::Group picture;
        if (m_library == Library::Both || m_libraryCovers.contains(recent.cover)) {
            picture.cover = recent.cover;
            picture.focusX = recent.focusX;
            picture.focusY = recent.focusY;
        }
        list << withCover({{QStringLiteral("label"), locale.createSeparatedList(parts)}, {QStringLiteral("chips"), recent.query.chips.size()},
                           {QStringLiteral("index"), list.size()}, {QStringLiteral("names"), names}}, picture);
    }
    return list;
}

const SearchSuggestions::Recent *SearchSuggestions::recent(int index) const {
    return index >= 0 && index < m_listed.size() ? &m_listed[index] : nullptr;
}

bool SearchSuggestions::takeBestCover(Recent &recent) const {
    // Without the index the count is of other photos. And a description has its best match already.
    if (!m_answer || m_outdated || m_old || m_answer->guessed || m_answer->all.best.cover.isEmpty() || !recent.query.text.isEmpty()
        || !same(recent.query.chips, m_chips))
        return false;
    const query::Shelf::Group &best = m_answer->all.best;
    if (m_answer->checkedCovers.contains(best.cover) && !m_answer->visibleCovers.contains(best.cover))
        return false; // hidden or deleted while it was counted
    if (recent.cover == best.cover && recent.focusX == best.focusX && recent.focusY == best.focusY)
        return false;
    recent.cover = best.cover;
    recent.focusX = best.focusX;
    recent.focusY = best.focusY;
    return true;
}

void SearchSuggestions::remember(const SearchQuery &query, const QString &cover, const PhotoLook &look) {
    if (query.isEmpty())
        return;
    Recent recent{query, cover, look.focusX, look.focusY};
    if (!takeBestCover(recent) && query.text.isEmpty()) {
        // Searched for again, maybe with the shelf closed: the best photo it had, rather than the first, until a count
        // finds another.
        const auto again = std::find_if(m_recents.cbegin(), m_recents.cend(), [&](const Recent &other) { return sameQuery(other.query, query); });
        if (again != m_recents.cend() && !again->cover.isEmpty() && (m_library == Library::Both || m_libraryCovers.contains(again->cover)))
            recent = *again;
    }
    // What only narrows the search before takes its place.
    const std::optional<SearchQuery> before = std::exchange(m_saved, query);
    const auto hasAllOf = [](const SearchQuery &some, const SearchQuery &all, bool onlyPlaces) {
        return std::all_of(all.chips.cbegin(), all.chips.cend(), [&](const SearchChip &chip) {
            return (onlyPlaces && chip.kind != SearchChip::Place)
                || std::any_of(some.chips.cbegin(), some.chips.cend(), [&](const SearchChip &other) { return other.sameAs(chip); });
        });
    };
    // Another place beside one widens it: photos in either are found.
    const bool narrows = before && query.text.startsWith(before->text) && hasAllOf(query, *before, false)
        && (!has(before->chips, SearchChip::Place) || hasAllOf(*before, query, true));
    const auto narrowed = [&](const Recent &other) { return narrows && sameQuery(other.query, *before); };
    m_libraryCovers.insert(recent.cover); // the search found it in the library chosen
    if (!m_recentsLoaded) {
        m_early.removeIf(narrowed);
        m_early << recent;
        return;
    }
    m_recents.removeIf(narrowed);
    addRecent(recent);
    saveRecents();
    if (!m_active && publishRecents()) // an open shelf keeps its tiles where they are
        emit recentsChanged();
}

void SearchSuggestions::endSearch() {
    m_saved.reset();
}

void SearchSuggestions::addRecent(const Recent &recent) {
    m_recents.removeIf([&](const Recent &other) { return readsSame(other.query, recent.query); });
    m_recents.prepend(recent);
    if (m_recents.size() > kMaxRecents)
        m_recents.resize(kMaxRecents);
}

bool SearchSuggestions::publishRecents() {
    QVector<Recent> list = m_recents;
    if (m_active) // the search shown is no search to go back to
        list.removeIf([this](const Recent &recent) { return readsSame(recent.query, {m_chips, m_text}); });
    const bool same = std::equal(list.cbegin(), list.cend(), m_listed.cbegin(), m_listed.cend(), [](const Recent &a, const Recent &b) {
        return sameQuery(a.query, b.query) && a.cover == b.cover && a.focusX == b.focusX && a.focusY == b.focusY;
    });
    m_listed = std::move(list);
    return !same;
}

void SearchSuggestions::forgetRecents(const QString &dataDir) {
    settingsPool().start([path = QDir(dataDir).filePath(QStringLiteral("settings.ini"))] {
        QSettings settings(path, QSettings::IniFormat);
        settings.remove(kRecentsKey);
    });
}

void SearchSuggestions::forgetLibrary() {
    // The recent searches, here and in settings.ini, also those still being read.
    ++m_recentsEpoch;
    m_saved.reset();
    m_early.clear();
    m_recents.clear();
    const bool hadRecents = !std::exchange(m_listed, {}).isEmpty();
    forgetRecents(m_paths.dataDir);
    if (hadRecents)
        emit recentsChanged();
    // The lists, their pictures and faces, and what was counted for them.
    m_answer.reset();
    m_unchosen.reset();
    m_order.reset();
    m_libraryCovers.clear();
    m_firstDay = 0;
    m_lastDay = -1;
    const bool hadLists = !m_people.isEmpty() || !m_places.isEmpty() || !m_years.isEmpty() || !m_months.isEmpty() || !m_bars.isEmpty();
    m_people = m_places = m_years = m_months = m_bars = {};
    if (hadLists)
        emit changed();
    if (!std::exchange(m_days, {}).isEmpty())
        emit daysChanged();
    m_towns.clear();
    m_townsOf.reset();
    m_townsCounting.reset();
    m_near.clear();
    const bool hadTowns = !m_foundTowns.isEmpty() || !m_guesses.isEmpty();
    m_foundTowns = m_guesses = {};
    if (hadTowns)
        emit townsChanged();
    emit forgotten();
    refresh();
}

void SearchSuggestions::forgetRecent(int index) {
    if (index < 0 || index >= m_listed.size())
        return;
    const SearchQuery query = m_listed.takeAt(index).query;
    m_recents.removeIf([&](const Recent &other) { return readsSame(other.query, query); });
    saveRecents();
    emit recentsChanged();
}

void SearchSuggestions::loadRecents() {
    settingsPool().start([this, epoch = m_recentsEpoch, path = QDir(m_paths.dataDir).filePath(QStringLiteral("settings.ini"))] {
        const QSettings settings(path, QSettings::IniFormat);
        QVector<Recent> recents;
        std::optional<Regions> regions; // read for the first place
        for (const QJsonValue &value : QJsonDocument::fromJson(settings.value(kRecentsKey).toString().toUtf8()).array()) {
            Recent recent{{{}, value[QLatin1String("text")].toString()}, value[QLatin1String("cover")].toString(),
                          qint8(value[QLatin1String("focusX")].toInt(-1)), qint8(value[QLatin1String("focusY")].toInt(-1))};
            bool known = true;
            for (const QJsonValue &json : value[QLatin1String("chips")].toArray()) {
                SearchChip chip = chipOf(json.toObject());
                if (chip.kind == SearchChip::Place && chip.id >= 0) {
                    // Its id now, by its name: another build of the regions file may have others. One that is gone takes
                    // its search with it.
                    if (!regions)
                        regions.emplace();
                    chip.id = regions->byKey(chip.names.value(0));
                    known = known && chip.id >= 0;
                }
                recent.query.chips << chip;
            }
            if (known && !recent.query.isEmpty())
                recents << recent;
        }
        QMetaObject::invokeMethod(this, [this, recents, epoch] {
            if (epoch == m_recentsEpoch) // the library may have gone since
                std::for_each(recents.crbegin(), recents.crend(), [this](const Recent &recent) { addRecent(recent); });
            m_recentsLoaded = true;
            for (const Recent &recent : std::as_const(m_early))
                addRecent(recent);
            if (!std::exchange(m_early, {}).isEmpty())
                saveRecents();
            publishRecents();
            emit recentsChanged();
            if ((m_outdated || m_old) && !m_counting)
                startCount(); // the shelf opened before they were here
        }, Qt::QueuedConnection);
    });
}

void SearchSuggestions::saveRecents() {
    QJsonArray list;
    for (const Recent &recent : std::as_const(m_recents)) {
        QJsonArray chips;
        for (const SearchChip &chip : recent.query.chips)
            chips << chipJson(chip);
        list << QJsonObject{{QStringLiteral("chips"), chips}, {QStringLiteral("text"), recent.query.text}, {QStringLiteral("cover"), recent.cover},
                            {QStringLiteral("focusX"), recent.focusX}, {QStringLiteral("focusY"), recent.focusY}};
    }
    settingsPool().start([path = QDir(m_paths.dataDir).filePath(QStringLiteral("settings.ini")),
                    json = QString::fromUtf8(QJsonDocument(list).toJson(QJsonDocument::Compact))] {
        QSettings settings(path, QSettings::IniFormat);
        settings.setValue(kRecentsKey, json);
    });
}

} // namespace chitra
