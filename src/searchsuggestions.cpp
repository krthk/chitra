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
#include <utility>

#include "indexreader.h"
#include "peoplecontroller.h"
#include "searchcontroller.h"
#include "translator.h"

namespace chitra {

namespace {

constexpr QLatin1String kRecentsKey("search/recents");

QString thumbUrl(const QString &key) {
    return key.isEmpty() ? QString() : QStringLiteral("image://chitra/thumb/") + QString::fromUtf8(QUrl::toPercentEncoding(key));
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

bool has(const QVector<SearchChip> &chips, SearchChip::Kind kind) {
    return std::any_of(chips.cbegin(), chips.cend(), [kind](const SearchChip &chip) { return chip.kind == kind; });
}

QJsonObject chipJson(const SearchChip &chip) {
    return {{QStringLiteral("kind"), int(chip.kind)}, {QStringLiteral("label"), chip.label}, {QStringLiteral("typed"), chip.typed},
            {QStringLiteral("names"), QJsonArray::fromStringList(chip.names)}, {QStringLiteral("firstDay"), chip.firstDay},
            {QStringLiteral("lastDay"), chip.lastDay}, {QStringLiteral("id"), chip.id}};
}

SearchChip chipOf(const QJsonObject &json) {
    QStringList names;
    for (const QJsonValue &name : json.value(QStringLiteral("names")).toArray())
        names << name.toString();
    return {SearchChip::Kind(std::clamp(json.value(QStringLiteral("kind")).toInt(), int(SearchChip::Person), int(SearchChip::Camera))),
            json.value(QStringLiteral("label")).toString(), json.value(QStringLiteral("typed")).toString(), names,
            json.value(QStringLiteral("firstDay")).toInt(), json.value(QStringLiteral("lastDay")).toInt(), json.value(QStringLiteral("id")).toInt()};
}

} // namespace

SearchSuggestions::SearchSuggestions(const IndexQuestion::Paths &paths, QObject *parent) : QObject(parent), m_paths(paths) {
    m_pool.setMaxThreadCount(1);
    m_pool.setExpiryTimeout(1000);
    m_ioPool.setMaxThreadCount(1);
    m_ioPool.setExpiryTimeout(1000);
    loadRecents();
}

SearchSuggestions::~SearchSuggestions() {
    ++m_generation;
    m_pool.waitForDone();
    m_ioPool.waitForDone();
}

void SearchSuggestions::setActive(bool active) {
    if (std::exchange(m_active, active) == active)
        return;
    emit activeChanged();
    if (m_active && m_outdated)
        refresh();
}

void SearchSuggestions::setChips(const QVector<SearchChip> &chips) {
    if (same(chips, m_chips))
        return;
    m_chips = chips;
    refresh();
}

void SearchSuggestions::setLibrary(Library library) {
    if (std::exchange(m_library, library) == library)
        return;
    m_unchosen.reset();
    refresh();
}

void SearchSuggestions::setNamed(const QVector<NamedPerson> &named) {
    if (m_named == named)
        return;
    m_named = named;
    rebuild();
}

void SearchSuggestions::setNames(std::shared_ptr<const SearchNames> names) {
    m_names = std::move(names);
    rebuild();
}

void SearchSuggestions::catalogChanged() {
    m_unchosen.reset();
    refresh();
}

void SearchSuggestions::setReady(bool ready) {
    if (std::exchange(m_ready, ready) != ready)
        emit readyChanged();
}

void SearchSuggestions::refresh() {
    m_outdated = true;
    ++m_generation; // what is counted now is for other chips, or an older catalog
    setReady(false);
    if (!m_active)
        return;
    if (m_chips.isEmpty() && m_unchosen) {
        take(m_unchosen);
        return;
    }
    m_pool.start([this, generation = m_generation.load(), chips = m_chips, library = m_library, paths = m_paths] {
        const auto stop = [this, generation] { return generation != m_generation; };
        if (stop())
            return;
        auto answer = std::make_shared<Answer>();
        QString error;
        const query::Filters filters = SearchController::filtersFor(chips, library);
        const query::IndexSearch wanted = SearchController::lookedFor(chips);
        const bool needsIndex = !wanted.people.isEmpty() || !wanted.words.isEmpty();
        IndexReader index(paths.dataDir);
        index.setStop(stop);
        const bool indexed = !paths.sampleLibrary && index.open(!wanted.words.isEmpty());
        query::Catalog catalog(paths.dataDir, paths.cacheDir);
        if ((indexed || !needsIndex) && catalog.open(&error)) {
            const bool places = !has(chips, SearchChip::Place);
            answer->all = catalog.shelf(filters, indexed ? &index : nullptr, wanted, places, indexed, stop, &error);
            answer->counted = indexed && error.isEmpty();
            if (!error.isEmpty() && !needsIndex && !stop()) { // the people can't be counted: the rest can
                error.clear();
                answer->all = catalog.shelf(filters, nullptr, wanted, places, false, stop, &error);
            }
            if (error.isEmpty() && has(chips, SearchChip::Date)) {
                query::Filters undated = filters;
                undated.from = undated.to = QDate();
                answer->undated = catalog.shelf(undated, needsIndex ? &index : nullptr, wanted, false, false, stop, &error);
            } else {
                answer->undated = answer->all;
            }
        }
        if (stop())
            return;
        if (!error.isEmpty() || (needsIndex && !indexed)) {
            *answer = {}; // nothing found then, as the search itself would find nothing
            if (error.isEmpty())
                error = index.failure().message;
        }
        QMetaObject::invokeMethod(this, [this, generation, answer = std::shared_ptr<const Answer>(std::move(answer)), error, unchosen = chips.isEmpty()] {
            if (generation != m_generation)
                return;
            if (!error.isEmpty())
                emit logged(QStringLiteral("Counting what to offer under the search field failed: %1").arg(error));
            else if (unchosen)
                m_unchosen = answer;
            take(answer);
        }, Qt::QueuedConnection);
    });
}

void SearchSuggestions::take(std::shared_ptr<const Answer> answer) {
    m_answer = std::move(answer);
    m_outdated = false;
    rebuild();
    setReady(true);
}

void SearchSuggestions::rebuild() {
    if (!m_answer)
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
        const auto counted = answer.all.people.constFind(person.name);
        const qint64 photos = !answer.counted ? -1 : counted == answer.all.people.cend() ? 0 : counted->photos;
        if (photos == 0 && !m_chips.isEmpty())
            continue;
        listed.insert(person.name);
        people.append({person.name, FaceImageProvider::urlFor(person), photos});
    }
    std::sort(people.begin(), people.end(), [](const Person &a, const Person &b) {
        return a.photos != b.photos ? a.photos > b.photos : a.name.localeAwareCompare(b.name) < 0;
    });
    QVariantList peopleList;
    const bool together = !chosen.isEmpty();
    for (const Person &person : std::as_const(people)) {
        peopleList << QVariantMap{{QStringLiteral("name"), person.name}, {QStringLiteral("face"), person.face},
                                  {QStringLiteral("photos"), person.photos}, {QStringLiteral("together"), together}};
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
            if (chip && it->photos < answer.all.total)
                places.append({it.key(), chip->label, &*it});
        }
    }
    std::sort(places.begin(), places.end(), [](const Place &a, const Place &b) {
        return a.group->photos != b.group->photos ? a.group->photos > b.group->photos : a.label.localeAwareCompare(b.label) < 0;
    });
    QVariantList placeList;
    for (const Place &place : places.mid(0, kMaxPlaces)) {
        placeList << QVariantMap{{QStringLiteral("id"), place.id}, {QStringLiteral("label"), place.label},
                                 {QStringLiteral("photos"), place.group->photos}, {QStringLiteral("cover"), thumbUrl(place.group->cover)}};
    }

    // Years, newest first. The newest day of a year or month has its newest photo.
    QVariantList yearList;
    if (!has(m_chips, SearchChip::Date)) {
        for (auto it = answer.all.days.crbegin(); it != answer.all.days.crend();) {
            const int year = it->first / 10000;
            if (year == 0)
                break;
            const QString cover = it->second.cover;
            qint64 photos = 0;
            for (; it != answer.all.days.crend() && it->first / 10000 == year; ++it)
                photos += it->second.photos;
            yearList << QVariantMap{{QStringLiteral("year"), year}, {QStringLiteral("firstDay"), year * 10000 + 101},
                                    {QStringLiteral("lastDay"), year * 10000 + 1231}, {QStringLiteral("photos"), photos},
                                    {QStringLiteral("cover"), thumbUrl(cover)}};
        }
    }

    // Months, oldest first, and every month of their span for the timeline.
    QVariantList monthList, barList;
    std::map<int, query::Shelf::Group> months; // by yyyymm
    for (const auto &[day, group] : answer.undated.days) {
        if (day == 0)
            continue;
        query::Shelf::Group &month = months[day / 100];
        month.photos += group.photos;
        month.cover = group.cover;
    }
    int year = 0;
    for (const auto &[month, group] : months) {
        const QDate first = dateOf(month * 100 + 1);
        const bool firstOfYear = std::exchange(year, first.year()) != first.year();
        monthList << QVariantMap{{QStringLiteral("firstDay"), localDay(first)},
                                 {QStringLiteral("lastDay"), localDay(first.addDays(first.daysInMonth() - 1))},
                                 {QStringLiteral("year"), first.year()}, {QStringLiteral("month"), first.month()},
                                 {QStringLiteral("label"), firstOfYear ? Translator::formatYearMonth(locale, first)
                                                                       : locale.standaloneMonthName(first.month(), QLocale::ShortFormat)},
                                 {QStringLiteral("photos"), group.photos}, {QStringLiteral("cover"), thumbUrl(group.cover)}};
    }
    if (!months.empty()) {
        for (QDate month = dateOf(months.begin()->first * 100 + 1), last = dateOf(months.rbegin()->first * 100 + 1); month <= last;
             month = month.addMonths(1)) {
            const auto found = months.find(month.year() * 100 + month.month());
            barList << QVariantMap{{QStringLiteral("firstDay"), localDay(month)},
                                   {QStringLiteral("lastDay"), localDay(month.addDays(month.daysInMonth() - 1))},
                                   {QStringLiteral("year"), month.year()}, {QStringLiteral("month"), month.month()},
                                   {QStringLiteral("photos"), found == months.end() ? 0 : found->second.photos}};
        }
    }

    const bool changes = peopleList != m_people || placeList != m_places || yearList != m_years || monthList != m_months
        || barList != m_bars;
    m_people = std::move(peopleList);
    m_places = std::move(placeList);
    m_years = std::move(yearList);
    m_months = std::move(monthList);
    m_bars = std::move(barList);
    if (changes)
        emit changed();
    rebuildDays();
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
        for (auto it = days.lower_bound(m_firstDay); it != days.end() && it->first <= m_lastDay; ++it) {
            list << QVariantMap{{QStringLiteral("firstDay"), it->first}, {QStringLiteral("lastDay"), it->first},
                                {QStringLiteral("label"), locale.toString(it->first % 100)}, {QStringLiteral("photos"), it->second.photos},
                                {QStringLiteral("cover"), thumbUrl(it->second.cover)}};
        }
    }
    if (list == m_days)
        return;
    m_days = std::move(list);
    emit daysChanged();
}

// Recent searches.

QVariantList SearchSuggestions::recents() const {
    QVariantList list;
    for (const Recent &recent : m_recents) {
        QStringList parts;
        for (const SearchChip &chip : recent.query.chips)
            parts << chip.label;
        if (!recent.query.text.isEmpty())
            parts << recent.query.text;
        list << QVariantMap{{QStringLiteral("label"), QLocale().createSeparatedList(parts)},
                            {QStringLiteral("cover"), thumbUrl(recent.cover)}, {QStringLiteral("chips"), recent.query.chips.size()}};
    }
    return list;
}

const SearchSuggestions::Recent *SearchSuggestions::recent(int index) const {
    return index >= 0 && index < m_recents.size() ? &m_recents[index] : nullptr;
}

void SearchSuggestions::remember(const SearchQuery &query, const QString &cover) {
    if (query.chips.size() < 2)
        return; // one chip is a tile already
    if (!m_recentsLoaded) {
        m_early << Recent{query, cover};
        return;
    }
    addRecent({query, cover});
    saveRecents();
    emit recentsChanged();
}

void SearchSuggestions::addRecent(const Recent &recent) {
    m_recents.removeIf([&](const Recent &other) { return other.query.text == recent.query.text && same(other.query.chips, recent.query.chips); });
    m_recents.prepend(recent);
    if (m_recents.size() > kMaxRecents)
        m_recents.resize(kMaxRecents);
}

void SearchSuggestions::forgetRecent(int index) {
    if (index < 0 || index >= m_recents.size())
        return;
    m_recents.remove(index);
    saveRecents();
    emit recentsChanged();
}

void SearchSuggestions::loadRecents() {
    m_ioPool.start([this, path = QDir(m_paths.dataDir).filePath(QStringLiteral("settings.ini"))] {
        const QSettings settings(path, QSettings::IniFormat);
        QVector<Recent> recents;
        for (const QJsonValue &value : QJsonDocument::fromJson(settings.value(kRecentsKey).toString().toUtf8()).array()) {
            Recent recent{{{}, value[QLatin1String("text")].toString()}, value[QLatin1String("cover")].toString()};
            for (const QJsonValue &chip : value[QLatin1String("chips")].toArray())
                recent.query.chips << chipOf(chip.toObject());
            if (recent.query.chips.size() >= 2)
                recents << recent;
        }
        QMetaObject::invokeMethod(this, [this, recents] {
            m_recents = recents.mid(0, kMaxRecents);
            m_recentsLoaded = true;
            for (const Recent &recent : std::as_const(m_early))
                addRecent(recent);
            if (!std::exchange(m_early, {}).isEmpty())
                saveRecents();
            emit recentsChanged();
        }, Qt::QueuedConnection);
    });
}

void SearchSuggestions::saveRecents() {
    QJsonArray list;
    for (const Recent &recent : std::as_const(m_recents)) {
        QJsonArray chips;
        for (const SearchChip &chip : recent.query.chips)
            chips << chipJson(chip);
        list << QJsonObject{{QStringLiteral("chips"), chips}, {QStringLiteral("text"), recent.query.text}, {QStringLiteral("cover"), recent.cover}};
    }
    m_ioPool.start([path = QDir(m_paths.dataDir).filePath(QStringLiteral("settings.ini")),
                    json = QString::fromUtf8(QJsonDocument(list).toJson(QJsonDocument::Compact))] {
        QSettings settings(path, QSettings::IniFormat);
        settings.setValue(kRecentsKey, json);
    });
}

} // namespace chitra
