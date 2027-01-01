#include "searchcontroller.h"

#include <QCoreApplication>
#include <QDate>
#include <QJsonObject>
#include <QLocale>
#include <QQmlEngine>

#include <algorithm>
#include <limits>
#include <numeric>
#include <utility>

#include "indexreader.h"
#include "indexworker.h"
#include "recorder.h"
#include "searchsuggestions.h"

namespace chitra {

namespace {

QDate dateOf(int localDay) {
    return QDate(localDay / 10000, localDay / 100 % 100, localDay % 100);
}

bool has(const SearchQuery &query, SearchChip::Kind kind) {
    return std::any_of(query.chips.begin(), query.chips.end(), [kind](const SearchChip &chip) { return chip.kind == kind; });
}

// A place of the map, not "No location".
bool hasPlace(const SearchQuery &query) {
    return std::any_of(query.chips.begin(), query.chips.end(), [](const SearchChip &chip) { return chip.kind == SearchChip::Place && !chip.isNoLocation(); });
}

// The words to look for in photos, each part in quotes.
QString quoted(const SearchQuery &query) {
    QStringList phrases;
    for (const SearchChip &chip : query.chips) {
        if (chip.kind == SearchChip::Words)
            phrases << QLatin1Char('"') + chip.label + QLatin1Char('"');
    }
    return phrases.join(QLatin1Char(' '));
}

// Those who have to be in the photos.
QVector<QStringList> people(const SearchQuery &query) {
    QVector<QStringList> all;
    for (const SearchChip &chip : query.chips) {
        if (chip.kind == SearchChip::Person)
            all << chip.names;
    }
    return all;
}

// The place of a search's photos around it (#894), as its chip names it; empty with several.
QString townOf(const SearchQuery &query) {
    QString town;
    for (const SearchChip &chip : query.chips) {
        if (chip.kind != SearchChip::Place)
            continue;
        if (!town.isEmpty())
            return {};
        town = chip.isNearTown() ? chip.names.value(0) : chip.label;
    }
    return town;
}

const char *kindKey(SearchChip::Kind kind) {
    static constexpr const char *kKeys[] = {"person", "date", "words", "place", "album", "kind", "camera", "similar", "file"};
    return kKeys[kind];
}

// The kinds of photo by the names the app has for them, in its language and in English.
void addKinds(SearchNames *names) {
    struct MediaName {
        int bit;
        QStringList names; // the first is shown
        QStringList also = {}; // in English only
    };
    static const MediaName kNames[] = {
        {MediaVideo, {"Videos", "Video"}},
        {MediaLive, {"Live Photos", "Live Photo"}},
        {MediaPortrait, {"Portrait"}, {"portraits"}},
        {MediaPanorama, {"Panoramas"}, {"panorama"}},
        {MediaTimelapse, {"Time-lapse"}, {"timelapse"}},
        {MediaSlomo, {"Slo-mo"}, {"slow motion"}},
        {MediaBurst, {"Bursts"}},
        {MediaScreenshot, {"Screenshots"}, {"screenshot"}},
        {MediaAnimated, {"Animated"}},
        {SearchChip::kFavorites, {"Favorites", "Favorite"}, {"favourites", "favourite"}},
    };
    for (const MediaName &kind : kNames) {
        QStringList called;
        for (const QString &name : kind.names)
            called << QCoreApplication::translate("Main", name.toUtf8().constData());
        const QString label = called.first();
        names->add(called + kind.names + kind.also, {SearchChip::MediaType, label, {}, {}, 0, 0, kind.bit});
    }
}

SearchNames searchNames(const query::Names &found) {
    SearchNames names;
    // In the order their readings are offered.
    for (const QString &person : found.people)
        names.addPerson(person);
    for (const query::Names::Place &place : found.places) {
        names.add(place.names, {SearchChip::Place, place.label, {}, {place.key}, 0, 0, place.region});
        if (!place.members.isEmpty())
            names.addGroup({place.region, place.names, place.members});
    }
    // After them: where a country or state has a town's name, it is read first.
    for (const query::Names::Town &town : found.towns)
        names.add({town.name, town.label}, {SearchChip::Place, town.label, {}, {town.name}, 0, 0, SearchChip::kTown});
    QVector<NearTowns::Town> near;
    near.reserve(found.near.size());
    for (const query::Names::NearTown &town : found.near)
        near.append({town.town, town.where});
    names.setNear(NearTowns(near));
    for (const query::Names::Album &album : found.albums)
        names.add({album.title}, {SearchChip::Album, album.title.simplified(), {}, {album.id}});
    addKinds(&names);
    for (const query::Names::Camera &camera : found.cameras) {
        const QString whole = camera.make + QLatin1Char(' ') + camera.model;
        names.add({camera.model, whole}, {SearchChip::Camera, camera.model.simplified(), {}, {whole}});
    }
    return names;
}

// The best of what was found: a search shows its own photos, then the partial matches, then those nearby.
const query::Matches &firstPart(const query::Found &found) {
    return !found.photos.photos.isEmpty() ? found.photos : !found.partial.photos.isEmpty() ? found.partial : found.nearby;
}

// A photo of `keys`, its source and id with this between.
QString keyAt(const PhotoKeys &keys, qsizetype at, QChar between) {
    const std::string_view source = keys.source(at), id = keys.id(at);
    return QString::fromUtf8(source.data(), qsizetype(source.size())) + between + QString::fromUtf8(id.data(), qsizetype(id.size()));
}

// A ranking in two groups: the photos at these places, in that order, and then the others as they were. Those below follow.
SearchHitsPtr confirmedApart(const SearchHits &found, const QList<qsizetype> &places) {
    QList<qsizetype> all(found.keys.size());
    std::iota(all.begin(), all.end(), 0);
    all = confirmedFirst(all, places);
    const auto group = [&](qsizetype from, qsizetype to) {
        auto hits = std::make_shared<SearchHits>();
        hits->ranked = true;
        for (; from < to; ++from)
            hits->keys.add(found.keys.source(all[from]), found.keys.id(all[from]));
        return hits;
    };
    auto out = std::make_shared<SearchHits>();
    out->ranked = true;
    out->below.push_back({kBestDay, group(0, places.size())});
    if (places.size() < all.size())
        out->below.push_back({kMoreDay, group(places.size(), all.size())});
    out->below.insert(out->below.end(), found.below.begin(), found.below.end());
    out->nearbyTown = found.nearbyTown;
    return out;
}

} // namespace

SearchController::SearchController(const IndexQuestion::Paths &paths, QObject *parent) : QObject(parent), m_paths(paths) {
    m_pool.setMaxThreadCount(1);
    m_pool.setExpiryTimeout(1000);
    m_namesPool.setMaxThreadCount(1);
    m_namesPool.setExpiryTimeout(1000);
    connect(&m_helper, &DescriptionHelper::answered, this, &SearchController::findInIndex);
    connect(&m_helper, &DescriptionHelper::failed, this, &SearchController::end);
    m_checkWait.setSingleShot(true);
    m_checkWait.setInterval(kCheckWait);
    connect(&m_checker, &CheckHelper::answered, this, &SearchController::checked);
    connect(&m_checker, &CheckHelper::failed, this, [this](IndexProblem problem, const QString &detail) {
        showUnchecked(detail);
        if (problem != IndexProblem::GpuBusy) // which passes, and is told at once
            missedChecks(problem == IndexProblem::NoChecker ? kMostMissed : 1);
    });
    // It started with a search that hasn't asked it anything, and may not.
    connect(&m_checker, &CheckHelper::failedUnasked, this, [this](IndexProblem problem, const QString &detail) {
        if (problem != IndexProblem::NoChecker) // a check that is asked for will say so
            return;
        m_checkCommand.reset();
        emit logged(QStringLiteral("Search not checked: %1").arg(detail));
        missedChecks(kMostMissed);
    });
    connect(&m_checkWait, &QTimer::timeout, this, [this] {
        showUnchecked(QStringLiteral("no answer yet"));
        missedChecks(1);
    });
}

SearchController::~SearchController() {
    stop();
    m_pool.waitForDone();
    m_namesPool.waitForDone();
}

SearchSuggestions *SearchController::suggestions() {
    if (!m_suggestions) {
        m_suggestions = std::make_unique<SearchSuggestions>(m_paths, this); // a child too, so that it can be found
        m_suggestions->setLibrary(m_library);
        m_suggestions->setNamed(m_named);
        m_suggestions->setNames(m_names);
        m_suggestions->setText(m_query.text);
        m_suggestions->setChips(m_query.chips);
        connect(m_suggestions.get(), &SearchSuggestions::logged, this, &SearchController::logged);
        connect(m_suggestions.get(), &SearchSuggestions::activeChanged, this, [this] {
            if (m_suggestions->isActive()) {
                m_shelfReadAgain = false;
                prepare(); // the names of its places, should the catalog have changed since they were read
            }
        });
        QQmlEngine::setObjectOwnership(m_suggestions.get(), QQmlEngine::CppOwnership);
        prepare(); // the names of places
    }
    return m_suggestions.get();
}

QObject *SearchController::suggestionsObject() {
    return suggestions();
}

bool SearchController::forgetLibrary() {
    m_named.clear();
    m_names.reset();
    m_namesOutdated = true;
    ++m_namesEpoch; // names still being read are of the library that went
    if (!m_suggestions)
        return false; // nothing to make now: making it would read the library being removed
    m_suggestions->setNamed({});
    m_suggestions->setNames(nullptr);
    m_suggestions->forgetLibrary();
    return true;
}

void SearchController::setNamed(const QVector<NamedPerson> &named) {
    m_named = named;
    if (m_suggestions)
        m_suggestions->setNamed(named);
}

QVariantList SearchController::chips() const {
    QVariantList list;
    for (const SearchChip &chip : m_query.chips) {
        QVariantMap entry{{QStringLiteral("kind"), QLatin1String(kindKey(chip.kind))}, {QStringLiteral("label"), chip.label}};
        if (chip.kind == SearchChip::Date) { // the date picker opens on them
            entry.insert(QStringLiteral("firstDay"), chip.firstDay);
            entry.insert(QStringLiteral("lastDay"), chip.lastDay);
        } else if (chip.kind == SearchChip::Similar) {
            entry.insert(QStringLiteral("photo"), chip.names.join(QLatin1Char('|')));
        }
        list << entry;
    }
    return list;
}

QVariantList SearchController::reading() const {
    QVariantList list;
    for (const SearchReading::Piece &piece : m_reading.pieces) {
        // Who a first name stands for, when it is one person.
        const QString label = !piece.chip ? piece.text
            : piece.chip->kind == SearchChip::Person && piece.chip->names.size() == 1 ? piece.chip->names.first() : piece.chip->label;
        list << QVariantMap{{QStringLiteral("kind"), piece.chip ? QLatin1String(kindKey(piece.chip->kind)) : QLatin1String("text")},
                            {QStringLiteral("label"), label}, {QStringLiteral("part"), piece.part}};
    }
    return list;
}

QString SearchController::problem() const {
    return indexProblemKey(m_shown ? m_shown->problem : IndexProblem::None);
}

int SearchController::unlocated() const {
    return m_shown && m_shown->problem == IndexProblem::None && !isOutdated() ? int(m_shown->unlocated) : 0;
}

QString SearchController::absentPlace() const {
    return m_shown && m_shown->problem == IndexProblem::None && !isOutdated() ? m_shown->absentPlace : QString();
}

QString SearchController::byFace() const {
    if (!m_shown || m_shown->problem != IndexProblem::None || !m_shown->hits)
        return {};
    return !has(m_shown->query, SearchChip::Person) ? QString() : m_shown->weak ? QStringLiteral("unsure") : QStringLiteral("likely");
}

void SearchController::setLibrary(Library library) {
    const bool before = isOutdated();
    m_library = library;
    if (m_suggestions)
        m_suggestions->setLibrary(library);
    if (isOutdated() != before)
        emit resultChanged();
}

void SearchController::setChecking(bool on) {
    if (std::exchange(m_checking, on) == on)
        return;
    m_missedChecks = 0;
    if (on)
        return;
    m_checkCommand.reset();
    m_checker.end();
    if (m_unchecked)
        endWith(takeUnchecked());
}

void SearchController::catalogChanged() {
    m_checker.forget();
    m_namesOutdated = true;
    if (m_suggestions)
        m_suggestions->catalogChanged(); // the shelf has its names read again when it next opens
    if (m_typed)
        prepare(); // what is on the line may be read another way now
}

void SearchController::indexChanged() {
    m_checker.forget();
    if (m_suggestions)
        m_suggestions->indexChanged(); // the people's numbers, and their order, when it next opens
}

bool SearchController::wantsNames() const {
    return m_typed || (m_suggestions && m_suggestions->isActive());
}

void SearchController::prepare() {
    if (m_namesOutdated)
        loadNames();
}

void SearchController::read(const QString &text) {
    m_typed = text;
    prepare();
    if (m_names)
        setReading(readNow(text, m_query.chips));
}

void SearchController::stopReading() {
    m_typed.reset();
    setReading({});
}

void SearchController::setReading(const SearchReading &reading) {
    const bool changed = !reading.pieces.isEmpty() || !m_reading.pieces.isEmpty();
    m_reading = reading;
    if (changed)
        emit readingChanged();
}

bool SearchController::turn(int part) {
    if (part < 0)
        part = int(m_reading.parts.size()) - 1;
    if (!m_typed || part < 0 || part >= m_reading.parts.size())
        return false;
    m_turns = m_reading.turned(part, m_turns);
    read(*m_typed);
    return true;
}

SearchReading SearchController::readNow(const QString &text, const QVector<SearchChip> &chips) const {
    return readSearch(text, chips, *m_names, QLocale(), QDate::currentDate(), m_turns);
}

void SearchController::loadNames() {
    if (std::exchange(m_loadingNames, true))
        return;
    m_namesOutdated = false;
    m_namesPool.start([this, paths = m_paths, epoch = m_namesEpoch] {
        QString error;
        query::Names found;
        query::Catalog catalog(paths.dataDir, paths.cacheDir);
        if (catalog.open(&error))
            found = catalog.names(&error);
        auto names = error.isEmpty() ? std::make_shared<const SearchNames>(searchNames(found)) : nullptr;
        QMetaObject::invokeMethod(this, [this, names = std::move(names), error, epoch] {
            if (epoch == m_namesEpoch) {
                namesLoaded(names, error);
                return;
            }
            m_loadingNames = false; // read before the library was removed: read again, if they are wanted
            if (wantsNames() || m_waiting)
                prepare();
        }, Qt::QueuedConnection);
    });
}

void SearchController::namesLoaded(std::shared_ptr<const SearchNames> names, const QString &error) {
    m_loadingNames = false;
    if (names)
        m_names = std::move(names);
    else
        m_namesOutdated = true; // for the next keystroke or search
    // The catalog changed while these were read. A search waits for one more reading only, or a
    // sync that brings batch after batch would hold it up; so does the open shelf, once each time it opens (#738).
    const bool again = m_waiting && m_namesOutdated && error.isEmpty() && !std::exchange(m_waiting->again, true);
    const bool shelfAgain = m_suggestions && m_suggestions->isActive() && m_namesOutdated && error.isEmpty()
        && !std::exchange(m_shelfReadAgain, true);
    // A closed shelf doesn't take names already old: it waits for new ones when it opens, rather than take its count
    // first and a new place after it.
    const bool stale = m_suggestions && !m_suggestions->isActive() && m_namesOutdated && error.isEmpty();
    // The shelf waits for them to show its lists; without any, it names no place.
    if (m_suggestions && !shelfAgain && !stale)
        m_suggestions->setNames(m_names ? m_names : std::make_shared<const SearchNames>());
    if (m_typed && m_names)
        setReading(readNow(*m_typed, m_query.chips));
    if (error.isEmpty() && (m_typed || again || shelfAgain))
        prepare();
    if (again && m_loadingNames)
        return;
    if (const auto waiting = std::exchange(m_waiting, std::nullopt)) {
        if (m_names) {
            start(readNow(waiting->text, waiting->chips).query);
        } else {
            setQuery({waiting->chips, waiting->text.simplified()});
            end(IndexProblem::Failed, error);
        }
    }
}

// These three start from what was picked last, also before it is in the field: a pick and then at once Enter, a
// chip's × or Backspace keep it.
void SearchController::run(const QString &text) {
    start(text, picked().chips);
}

void SearchController::removeChip(int index, const QString &text) {
    if (index < 0 || index >= m_query.chips.size())
        return;
    QVector<SearchChip> chips = picked().chips;
    const SearchChip going = m_query.chips[index]; // as the field shows them
    chips.removeIf([&](const SearchChip &chip) { return chip.sameAs(going); });
    start(text, chips);
}

QString SearchController::takeLastChipAsText() {
    SearchQuery query = picked();
    if (query.chips.isEmpty())
        return {};
    stop();
    emit superseded();
    const SearchChip chip = query.chips.takeLast();
    // A chip from the shelf, or from a recent search kept before chips had them, may have no typed words: its name then.
    // "No location" and a photo to be like were never typed, and go.
    const QString words = chip.isNoLocation() || chip.kind == SearchChip::Similar ? QString() : chip.typed.simplified().isEmpty() ? chip.label : chip.typed;
    if (chip.kind != SearchChip::Words && !words.isEmpty()) { // quotes say what is meant: those are read again
        // It goes in front of the text.
        for (SearchTurn &turn : m_turns)
            turn.nth += turn.words == words;
        m_turns << SearchTurn{words, 0, true, {}};
    }
    setQuery(query);
    return words;
}

void SearchController::startOver() {
    m_turns.clear();
    if (picked().chips.isEmpty() && !(m_running && m_runsWithChips))
        return;
    stop();
    emit superseded();
    setQuery({});
}

const SearchQuery &SearchController::picked() const {
    return m_picked ? *m_picked : m_query;
}

QVariantMap SearchController::pickedDates() const {
    const SearchChip *date = picked().date();
    return date ? QVariantMap{{QStringLiteral("firstDay"), date->firstDay}, {QStringLiteral("lastDay"), date->lastDay}} : QVariantMap();
}

bool SearchController::pick(SearchQuery query) {
    query = query.settled();
    groupChips(&query.chips);
    const SearchQuery &before = picked();
    if (query.text == before.text && query.chips.size() == before.chips.size()
        && std::equal(query.chips.cbegin(), query.chips.cend(), before.chips.cbegin(), [](const SearchChip &a, const SearchChip &b) { return a.sameAs(b); }))
        return false;
    start(query);
    m_picked = query; // the next pick adds to it, also before it is in the field
    return true;
}

bool SearchController::pick(const SearchChip &chip, const QVariant &typed) {
    SearchQuery query = picked();
    if (typed.typeId() == QMetaType::QString) {
        // Typed in place of the description: read with the chips, as Enter would read it, before the pick, which
        // wins over what it says (a month chosen in the picker over the year typed).
        const QString text = typed.toString();
        query = m_names ? readNow(text, query.chips).query : SearchQuery{query.chips, text.simplified()};
    }
    if (chip.kind == SearchChip::Date) // in place of the date there is
        query.chips.removeIf([](const SearchChip &other) { return other.kind == SearchChip::Date; });
    if (std::none_of(query.chips.cbegin(), query.chips.cend(), [&](const SearchChip &other) { return other.sameAs(chip); }))
        query.chips << chip;
    return pick(query);
}

bool SearchController::pickPerson(const QString &name, const QVariant &typed) {
    return !people(picked()).contains(QStringList{name}) && pick(SearchChip{SearchChip::Person, name, name, {name}}, typed);
}

bool SearchController::pickPlace(int id, const QVariant &typed) {
    std::optional<SearchChip> place = m_names ? m_names->place(id) : std::nullopt;
    if (!place || std::any_of(picked().chips.cbegin(), picked().chips.cend(), [&](const SearchChip &chip) { return chip.sameAs(*place); }))
        return false;
    place->typed = place->label; // what Backspace turns it back into
    return pick(*place, typed);
}

bool SearchController::pickTown(const QString &name, const QVariant &typed) {
    std::optional<SearchChip> town = m_names ? m_names->town(name) : std::nullopt;
    if (!town || std::any_of(picked().chips.cbegin(), picked().chips.cend(), [&](const SearchChip &chip) { return chip.sameAs(*town); }))
        return false;
    town->typed = town->label; // what Backspace turns it back into
    return pick(*town, typed);
}

bool SearchController::pickNearTown(const QString &name, double lat, double lon, const QVariant &typed) {
    std::optional<SearchChip> town = m_names ? m_names->near().at(name, lat, lon) : std::nullopt;
    if (!town || std::any_of(picked().chips.cbegin(), picked().chips.cend(), [&](const SearchChip &chip) { return chip.sameAs(*town); }))
        return false;
    return pick(*town, typed);
}

bool SearchController::pickDates(int firstDay, int lastDay, const QVariant &typed) {
    if (!dateOf(firstDay).isValid() || !dateOf(lastDay).isValid())
        return false;
    return pick(dateChip(firstDay, lastDay, QLocale()), typed);
}

void SearchController::recordShelf(const QString &action, const QString &detail) const {
    rec::shelf(action, detail);
}

bool SearchController::pickRecent(int index) {
    const SearchSuggestions::Recent *recent = m_suggestions ? m_suggestions->recent(index) : nullptr;
    return recent && pick(recent->query);
}

void SearchController::showUnlocated() {
    if (unlocated() == 0)
        return;
    SearchQuery query = m_shown->query;
    query.chips.removeIf([](const SearchChip &chip) { return chip.kind == SearchChip::Place; });
    query.chips << SearchChip{SearchChip::Place, tr("No location"), {}, {}, 0, 0, SearchChip::kNoLocation};
    start(query);
}

void SearchController::openPerson(const QString &personId, const QString &name) {
    openTogether({QVariantMap{{QStringLiteral("id"), personId}, {QStringLiteral("name"), name}}});
}

void SearchController::openTogether(const QVariantList &people) {
    SearchQuery query;
    for (const QVariant &person : people) {
        const QVariantMap p = person.toMap();
        const QString name = p.value(QStringLiteral("name")).toString();
        query.chips.append(SearchChip{SearchChip::Person, name, name, {p.value(QStringLiteral("id")).toString()}});
    }
    open(query);
}

void SearchController::openSimilar(const QString &source, const QString &id) {
    open(SearchQuery{{SearchChip{SearchChip::Similar, tr("Similar to this photo"), {}, {source, id}}}, {}});
}

void SearchController::openTown(const QString &town, int firstDay, int lastDay) {
    if (town.isEmpty() || !dateOf(firstDay).isValid() || !dateOf(lastDay).isValid())
        return;
    // As the search field calls it, once it has read the towns.
    const std::optional<SearchChip> known = m_names ? m_names->town(town) : std::nullopt;
    SearchChip place = known.value_or(SearchChip{SearchChip::Place, town, {}, {town}, 0, 0, SearchChip::kTown});
    place.typed = place.label;
    open(SearchQuery{{place, dateChip(firstDay, lastDay, QLocale())}, {}});
}

void SearchController::rerun() {
    if (m_shown)
        start(m_shown->query);
}

void SearchController::show(SearchResultPtr result) {
    const bool again = m_again && result && result == m_found; // its photos were being read already
    stop();
    if (again) {
        QMetaObject::invokeMethod(this, [this, generation = m_generation.load()] {
            if (generation == m_generation) // nothing newer runs, or was stopped
                rerun();
        }, Qt::QueuedConnection);
    }
    const bool changed = m_shown != result;
    m_shown = std::move(result);
    if (!m_shown)
        m_turns.clear();
    setQuery(m_shown ? m_shown->query : SearchQuery{});
    if (changed)
        emit resultChanged();
}

void SearchController::runAgain() {
    m_again = m_running;
    if (m_unchecked) // nobody will see what is being checked: not one more wait for that first
        endWith(takeUnchecked());
}

void SearchController::cancel() {
    show(m_shown);
}

void SearchController::setQuery(const SearchQuery &query) {
    m_query = query;
    groupChips(&m_query.chips);
    if (m_suggestions) {
        m_suggestions->setText(m_query.text);
        m_suggestions->setChips(m_query.chips);
        if (m_query.isEmpty()) // what comes next is another search, with a recent search of its own
            m_suggestions->endSearch();
    }
    emit queryChanged();
    if (m_typed)
        read(*m_typed); // after these chips
}

void SearchController::setRunning(bool running) {
    if (std::exchange(m_running, running) != running)
        emit runningChanged();
}

void SearchController::stop() {
    drop();
    setRunning(false);
}

void SearchController::drop() {
    ++m_generation;
    m_picked.reset();
    m_again = false;
    m_found.reset();
    m_waiting.reset();
    m_helper.stop();
    m_checkCommand.reset();
    if (m_unchecked)
        takeUnchecked();
}

// Both take their own copies: what they are given may be the pick, which drop() forgets.
void SearchController::start(const QString &text, QVector<SearchChip> chips) {
    const QString words = text.simplified();
    m_turns.removeIf([&](const SearchTurn &turn) { return !words.contains(turn.words); });
    prepare();
    // As the line shows it, or by the names the catalog has now.
    const bool known = m_names && (m_typed || words.isEmpty() || !m_loadingNames);
    const std::optional<SearchReading> reading = known ? std::optional(readNow(text, chips)) : std::nullopt;
    stopReading();
    if (reading) {
        start(reading->query);
        return;
    }
    drop();
    setRunning(true);
    emit superseded();
    m_waiting = Waiting{text, std::move(chips)};
    m_runsWithChips = true; // the words can be names
}

void SearchController::open(SearchQuery query) {
    start(std::move(query));
    m_opened = true;
}

void SearchController::start(SearchQuery query) {
    query = query.settled();
    m_opened = false;
    drop();
    setRunning(true);
    m_runsWithChips = !query.chips.isEmpty();
    emit superseded();
    const int generation = m_generation;
    m_pool.start([this, generation, query = std::move(query), paths = m_paths, checks = mayCheck()] {
        QString error;
        // Only a description needs the worker, for its vector.
        const bool asks = !query.text.isEmpty(), byWords = has(query, SearchChip::Words);
        const bool indexed = asks || byWords || has(query, SearchChip::Person) || query.similar();
        IndexQuestion::Prepared prepared;
        std::optional<indexworker::Command> check;
        bool nobody = false; // goes by that name any more: no photo matches
        if (indexed && paths.sampleLibrary) {
            prepared.problem = IndexProblem::SampleLibrary;
        } else if (asks) {
            // Before the model is loaded for nothing.
            IndexReader index(paths.dataDir);
            index.setStop([this, generation] { return generation != m_generation; });
            const QVector<QStringList> who = people(query);
            query::Catalog catalog(paths.dataDir, paths.cacheDir);
            if (index.open(byWords) && (who.isEmpty() || (catalog.open(&error) && catalog.canFind(who, index, &error))))
                prepared = IndexQuestion::prepare(DescriptionHelper::arguments(), paths);
            else if (index.failure().code.isEmpty())
                prepared = {IndexProblem::Failed, error, {}};
            else {
                prepared = {indexProblemOf(index.failure().code), index.failure().message, {}};
                nobody = prepared.problem == IndexProblem::None;
            }
            if (checks && prepared.problem == IndexProblem::None && !nobody) {
                if (const auto checker = IndexQuestion::prepare(CheckHelper::arguments(), paths); checker.problem == IndexProblem::None)
                    check = checker.command;
            }
        }
        QMetaObject::invokeMethod(this, [this, generation, query, prepared, check, nobody, indexed, asks] {
            if (generation != m_generation)
                return;
            setQuery(query);
            if (query.isEmpty()) {
                setRunning(false);
                emit emptied();
            } else if (prepared.problem != IndexProblem::None || nobody) {
                end(prepared.problem, prepared.error);
            } else if (indexed && !asks) {
                findInIndex({});
            } else if (!asks && !query.isViewFilter()) {
                findInCatalog();
            } else if (!asks) {
                endWith({m_query, nullptr, false, IndexProblem::None, {}});
            } else {
                if (check && mayCheck()) { // its model loads while the description is looked at
                    m_checkCommand = check;
                    m_checker.startEarly(*check);
                }
                m_helper.ask(query.text, prepared.command); // may answer at once
            }
        }, Qt::QueuedConnection);
    });
}

query::Filters SearchController::filtersFor(const QVector<SearchChip> &chips, Library library) {
    query::Filters filters;
    filters.library = library;
    for (const SearchChip &chip : chips) {
        if (chip.kind == SearchChip::Date) {
            filters.from = dateOf(chip.firstDay);
            filters.to = dateOf(chip.lastDay);
        } else if (chip.kind == SearchChip::Place && chip.id == SearchChip::kTown)
            filters.towns << chip.names;
        else if (chip.isNearTown())
            filters.around << chip.near;
        else if (chip.isNoLocation())
            filters.noLocation = true;
        else if (chip.kind == SearchChip::Place)
            filters.regions << chip.id;
        else if (chip.kind == SearchChip::Album)
            filters.albums << chip.names;
        else if (chip.kind == SearchChip::Camera)
            filters.cameras << chip.names;
        else if (chip.kind == SearchChip::FileName)
            filters.fileNames << chip.names;
        else if (chip.kind == SearchChip::MediaType && chip.id == SearchChip::kFavorites)
            filters.favorite = true;
        else if (chip.kind == SearchChip::MediaType)
            filters.mediaKinds << chip.id;
    }
    return filters;
}

query::IndexSearch SearchController::lookedFor(const QVector<SearchChip> &chips) {
    query::IndexSearch wanted;
    wanted.words = quoted({chips, {}});
    wanted.people = people({chips, {}});
    return wanted;
}

void SearchController::findInIndex(const QByteArray &answer) {
    query::IndexSearch wanted;
    wanted.words = quoted(m_query);
    wanted.people = people(m_query);
    wanted.description = m_query.text;
    // No floor when quoted text is searched for too: that has already narrowed the photos, so the
    // description only orders them. Nor for a photo to be like, as `chitra search --like` has none.
    const bool described = !m_query.text.isEmpty();
    if (described && wanted.words.isEmpty())
        wanted.minScore = query::kMinDescriptionScore;
    const bool ranked = m_query.isRanked();
    QStringList like; // the source and id of that photo
    if (const SearchChip *photo = m_query.similar()) {
        like = photo->names;
        wanted.withoutId = like.value(1);
    }
    // A photo without a location is in no place: how many of those match a description too (#664).
    const bool placed = described && hasPlace(m_query);
    m_pool.start([this, generation = m_generation.load(), ranked, described, placed, town = townOf(m_query), filters = filters(), wanted, like, answer,
                  names = m_names, paths = m_paths]() mutable {
        QString error;
        query::Found found;
        qsizetype unlocated = 0;
        PhotoLook look; // the first match's: the picture of a recent search
        QString absent;
        IndexReader index(paths.dataDir);
        index.setStop([this, generation] { return generation != m_generation; });
        query::Catalog catalog(paths.dataDir, paths.cacheDir);
        if (index.open(!wanted.words.isEmpty()) && (!described || index.describedVector(answer, &wanted.vector))
            && (like.isEmpty() || index.storedVector(like.value(0), like.value(1), &wanted.vector)) && catalog.open(&error)) {
            found = catalog.find(filters, &index, wanted, ranked ? kMaxRanked : std::numeric_limits<int>::max(),
                                 [this, generation] { return generation != m_generation; }, &error);
            if (placed && error.isEmpty()) {
                filters.regions.clear();
                filters.towns.clear();
                filters.around.clear();
                filters.noLocation = true;
                unlocated = catalog.match(filters, index, wanted, 1, &error).total;
            }
            // A place no photo is in is only described (#914). One that could be a chip has photos.
            if (described && names) {
                for (const QString &name : placeNamesIn(wanted.description)) {
                    if (!names->hasPlace(name))
                        absent = catalog.absentPlaceCalled(name, &error);
                    if (!absent.isEmpty())
                        break;
                }
            }
            const auto &photos = firstPart(found).photos;
            if (index.failure().code.isEmpty() && !photos.isEmpty())
                look = index.look(photos.first().source, photos.first().id);
        }
        if (!index.failure().code.isEmpty()) {
            QMetaObject::invokeMethod(this, [this, generation, failure = index.failure()] {
                if (generation == m_generation)
                    end(indexProblemOf(failure.code), failure.message);
            }, Qt::QueuedConnection);
            return;
        }
        showHits(generation, found, ranked, town, error, unlocated, look, absent);
    });
}

void SearchController::findInCatalog() {
    m_pool.start([this, generation = m_generation.load(), town = townOf(m_query), filters = filters(), paths = m_paths] {
        QString error;
        query::Found found;
        query::Catalog catalog(paths.dataDir, paths.cacheDir);
        if (catalog.open(&error))
            found = catalog.find(filters, nullptr, {}, std::numeric_limits<int>::max(), [this, generation] { return generation != m_generation; }, &error);
        showHits(generation, found, false, town, error);
    });
}

void SearchController::showHits(int generation, const query::Found &found, bool ranked, const QString &nearbyTown, const QString &error, qsizetype unlocated,
                                const PhotoLook &look, const QString &absentPlace) {
    if (generation != m_generation)
        return;
    const auto hitsOf = [](const query::Matches &matches, bool ranked) {
        auto hits = std::make_shared<SearchHits>();
        hits->ranked = ranked;
        for (const query::Matches::Match &photo : matches.photos) {
            const QByteArray source = photo.source.toUtf8(), id = photo.id.toUtf8();
            hits->keys.add({source.constData(), size_t(source.size())}, {id.constData(), size_t(id.size())});
        }
        return hits;
    };
    const query::Matches &first = firstPart(found);
    // Only photos below its own: there is no day to show.
    const auto all = hitsOf(found.photos, ranked || (found.photos.photos.isEmpty() && !first.photos.isEmpty()));
    for (const auto &[day, matches] : {std::pair{kPartialDay, &found.partial}, {kNearbyDay, &found.nearby}}) {
        if (!matches->photos.isEmpty())
            all->below.push_back({day, hitsOf(*matches, true)});
    }
    all->nearbyTown = nearbyTown;
    const SearchHitsPtr hits = all;
    const QString cover = first.photos.isEmpty() ? QString() : first.photos.first().source + QLatin1Char('|') + first.photos.first().id;
    const bool capped = ranked && std::max({found.photos.total, found.partial.total, found.nearby.total}) > kMaxRanked;
    QMetaObject::invokeMethod(this, [this, generation, hits, capped, weak = !first.weakPeople.isEmpty(), error, cover, unlocated, look, absentPlace] {
        if (generation != m_generation)
            return;
        if (!error.isEmpty()) {
            end(IndexProblem::Failed, error);
            return;
        }
        SearchResult result{m_query, hits, capped, IndexProblem::None, {}, weak, Library::Both, cover, unlocated, look, absentPlace};
        if (m_checkCommand && hits->keys.size() > 0 && !m_again)
            check(std::move(result));
        else
            endWith(std::move(result));
    }, Qt::QueuedConnection);
}

// The photos that are on screen stay until the answer, or the end of the wait: what is shown isn't put in another order.
void SearchController::check(SearchResult result) {
    QStringList photos;
    for (qsizetype at = 0; at < std::min<qsizetype>(result.hits->keys.size(), kCheckedPhotos); ++at)
        photos << keyAt(result.hits->keys, at, QLatin1Char(':'));
    const QString text = result.query.text;
    m_unchecked = std::move(result);
    m_checkBegan = rec::now();
    m_checkWait.start();
    m_checker.ask(text, photos, *m_checkCommand); // may answer, or fail, at once
}

SearchResult SearchController::takeUnchecked() {
    m_checkWait.stop();
    m_checker.stop(); // it may still be looking: for nobody
    return *std::exchange(m_unchecked, std::nullopt);
}

void SearchController::checked(const QByteArray &answer) {
    SearchResult result = takeUnchecked();
    m_missedChecks = 0;
    const QList<Likely> first = CheckHelper::likely(answer);
    const auto lookedAt = first.size() - first.count(Likely());
    const QList<qsizetype> places = confirmedPlaces(first);
    if (lookedAt > 0) // else no photo's image was here
        result.confirmed = int(places.size());
    if (!places.isEmpty()) {
        result.hits = confirmedApart(*result.hits, places);
        if (places.first() != 0) { // the picture of a recent search is its first photo
            result.cover = keyAt(result.hits->below.front().hits->keys, 0, QLatin1Char('|'));
            result.look = {};
        }
    }
    if (rec::on())
        rec::log(QStringLiteral("Search checked in %1 ms: %2 of %3 confirmed").arg((rec::now() - m_checkBegan) / 1000000).arg(places.size()).arg(lookedAt));
    endWith(std::move(result));
}

void SearchController::missedChecks(int more) {
    const bool gaveUp = m_missedChecks >= kMostMissed;
    m_missedChecks += more;
    if (!gaveUp && m_missedChecks >= kMostMissed)
        emit checkingStopped();
}

void SearchController::showUnchecked(const QString &why) {
    emit logged(QStringLiteral("Search not checked after %1 ms: %2").arg((rec::now() - m_checkBegan) / 1000000).arg(why));
    endWith(takeUnchecked());
}

void SearchController::viewFiltered(const SearchResultPtr &result, const QString &cover) {
    if (result && !result->hits && result->problem == IndexProblem::None && !cover.isEmpty())
        suggestions()->remember(result->query, cover);
}

void SearchController::end(IndexProblem problem, const QString &detail) {
    if (problem == IndexProblem::Failed || problem == IndexProblem::NoRuntime)
        emit logged(QStringLiteral("Search failed: %1").arg(detail));
    SearchResult result{m_query, std::make_shared<const SearchHits>(), false, problem, {}};
    if (problem == IndexProblem::NoPicture) {
        // The index names the first one without; with several people it can be any of them.
        QStringList people;
        for (const SearchChip &chip : m_query.chips) {
            if (chip.kind == SearchChip::Person)
                people << chip.label;
        }
        result.person = QLocale().createSeparatedList(people);
    }
    endWith(std::move(result));
}

void SearchController::endWith(SearchResult result) {
    if (m_again) {
        const bool opened = m_opened;
        start(result.query);
        m_opened = opened;
        return;
    }
    result.library = m_library;
    result.opened = m_opened;
    // Something to search for again, from the shelf, once it found photos. Those of a filter for the view
    // (no hits) are found as the grid reads them: viewFiltered(). A photo to be like is not kept: it may be deleted.
    if (result.problem == IndexProblem::None && result.hits && !result.cover.isEmpty() && !result.query.similar())
        suggestions()->remember(result.query, result.cover, result.look);
    m_found = std::make_shared<const SearchResult>(std::move(result));
    emit found(SearchResultPtr(m_found)); // a copy: whoever gets it may stop this
}

} // namespace chitra
