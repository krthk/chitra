#include "searchcontroller.h"

#include <QDate>
#include <QJsonArray>
#include <QJsonDocument>
#include <QJsonObject>
#include <QLocale>

#include <algorithm>
#include <limits>
#include <utility>

#include "indexreader.h"
#include "indexworker.h"

namespace chitra {

namespace {

// The least a photo must score for a description to show it here: a floor on the cosine similarity,
// measured for the current model (SigLIP 2 base) in #475, and to be measured again if the model
// changes. Below it is mostly noise; above it is no proof of a match. Not for scores of other things
// (faces, text in photos), and `chitra search` has no floor unless asked. Nor is there one when quoted
// text is searched for too: that has already narrowed the photos, so the description only orders them.
constexpr double kMinDescriptionScore = 0.09;

QDate dateOf(int localDay) {
    return QDate(localDay / 10000, localDay / 100 % 100, localDay % 100);
}

bool has(const SearchQuery &query, SearchChip::Kind kind) {
    return std::any_of(query.chips.begin(), query.chips.end(), [kind](const SearchChip &chip) { return chip.kind == kind; });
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

// What to ask the worker: for a description's vector, or, as only it can compare faces, for all of a
// search with people. Empty when neither is needed.
QStringList question(const SearchQuery &query) {
    if (!has(query, SearchChip::Person))
        return query.text.isEmpty() ? QStringList() : QStringList{QStringLiteral("embed"), QStringLiteral("--json"), QStringLiteral("--text=") + query.text};
    QStringList args{QStringLiteral("query"), QStringLiteral("--json")};
    for (const SearchChip &chip : query.chips) {
        if (chip.kind == SearchChip::Person && chip.names.size() == 1)
            args << QStringLiteral("--person=") + chip.names.first();
        else if (chip.kind == SearchChip::Person)
            args << QStringLiteral("--person") << chip.names;
    }
    if (const QString words = quoted(query); !words.isEmpty())
        args << QStringLiteral("--ocr=") + words;
    if (!query.text.isEmpty())
        args << QStringLiteral("--text=") + query.text << QStringLiteral("--top") << QString::number(indexworker::kEveryPhoto);
    if (const SearchChip *date = query.date()) {
        args << QStringLiteral("--from=") + dateOf(date->firstDay).toString(Qt::ISODate)
             << QStringLiteral("--to=") + dateOf(date->lastDay).toString(Qt::ISODate);
    }
    return args;
}

} // namespace

SearchController::SearchController(const IndexQuestion::Paths &paths, QObject *parent) : QObject(parent), m_paths(paths) {
    m_pool.setMaxThreadCount(1);
    m_pool.setExpiryTimeout(1000);
    connect(&m_question, &IndexQuestion::answered, this, &SearchController::answered);
    connect(&m_question, &IndexQuestion::failed, this, &SearchController::end);
}

SearchController::~SearchController() {
    stop();
    m_pool.waitForDone();
}

QVariantList SearchController::chips() const {
    static constexpr const char *kKinds[] = {"person", "date", "words"};
    QVariantList list;
    for (const SearchChip &chip : m_query.chips)
        list << QVariantMap{{QStringLiteral("kind"), QLatin1String(kKinds[chip.kind])}, {QStringLiteral("label"), chip.label}};
    return list;
}

QString SearchController::problem() const {
    return indexProblemKey(m_shown ? m_shown->problem : IndexProblem::None);
}

QString SearchController::byFace() const {
    if (!m_shown || m_shown->problem != IndexProblem::None || !m_shown->hits)
        return {};
    return !has(m_shown->query, SearchChip::Person) ? QString() : m_shown->weak ? QStringLiteral("unsure") : QStringLiteral("likely");
}

void SearchController::setLibrary(Library library) {
    const bool before = isOutdated();
    m_library = library;
    if (isOutdated() != before)
        emit resultChanged();
}

void SearchController::run(const QString &text) {
    start(text, m_query.chips);
}

void SearchController::removeChip(int index, const QString &text) {
    QVector<SearchChip> chips = m_query.chips;
    if (index < 0 || index >= chips.size())
        return;
    chips.remove(index);
    start(text, chips);
}

QString SearchController::takeLastChipAsText() {
    if (m_query.chips.isEmpty())
        return {};
    stop();
    emit superseded();
    SearchQuery query = m_query;
    const SearchChip chip = query.chips.takeLast();
    if (chip.kind != SearchChip::Words) // quotes say what is meant: those are read again
        m_plain << chip.typed;
    setQuery(query);
    return chip.typed;
}

void SearchController::openPerson(const QString &personId, const QString &name) {
    start({}, {SearchChip{SearchChip::Person, name, name, {personId}}});
}

void SearchController::rerun() {
    if (m_shown)
        start(m_shown->query.text, m_shown->query.chips);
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
        m_plain.clear();
    setQuery(m_shown ? m_shown->query : SearchQuery{});
    if (changed)
        emit resultChanged();
}

void SearchController::cancel() {
    show(m_shown);
}

void SearchController::setQuery(const SearchQuery &query) {
    m_query = query;
    emit queryChanged();
}

void SearchController::setRunning(bool running) {
    if (std::exchange(m_running, running) != running)
        emit runningChanged();
}

void SearchController::stop() {
    ++m_generation;
    m_again = false;
    m_found.reset();
    m_question.stop();
    setRunning(false);
}

void SearchController::start(const QString &text, const QVector<SearchChip> &chips) {
    stop();
    emit superseded();
    const int generation = m_generation;
    m_plain.removeIf([&](const QString &words) { return !text.contains(words); });
    setRunning(true);
    // Read on the GUI thread, after superseded(): what that ended no longer counts as running.
    const std::optional<QVector<NamedPerson>> named = m_named ? m_named() : std::nullopt;
    m_pool.start([this, generation, text, chips, plain = m_plain, paths = m_paths, named] {
        QStringList names;
        QString error;
        if (named) {
            for (const NamedPerson &person : *named) {
                if (!person.pet) // nobody finds pets by their face: the name is a word like any other
                    names << person.name;
            }
        } else if (query::Catalog catalog(paths.dataDir, paths.cacheDir); catalog.open(&error)) {
            const QJsonArray people = catalog.people(false, &error).value(QStringLiteral("people")).toArray();
            for (const QJsonValue &person : people) {
                if (!person[QStringLiteral("pet")].toBool())
                    names << person[QStringLiteral("name")].toString();
            }
        }
        const SearchQuery query = parseSearch(text, chips, names, QLocale(), QDate::currentDate().year(), plain);

        const QStringList arguments = question(query);
        const bool byWords = has(query, SearchChip::Words), indexed = byWords || !arguments.isEmpty();
        IndexQuestion::Prepared prepared;
        if (!error.isEmpty()) {
            prepared = {IndexProblem::Failed, error, {}};
        } else if (indexed && paths.sampleLibrary) {
            prepared.problem = IndexProblem::SampleLibrary;
        } else if (indexed && !has(query, SearchChip::Person)) {
            // Before the model is loaded for nothing.
            if (IndexReader index(paths.dataDir); !index.open(byWords))
                prepared = {indexProblemOf(index.failure().code), index.failure().message, {}};
        }
        if (prepared.problem == IndexProblem::None && !arguments.isEmpty())
            prepared = IndexQuestion::prepare(arguments, paths);
        QMetaObject::invokeMethod(this, [this, generation, query, prepared, indexed, asks = !arguments.isEmpty()] {
            if (generation != m_generation)
                return;
            setQuery(query);
            if (query.isEmpty()) {
                setRunning(false);
                emit emptied();
            } else if (prepared.problem != IndexProblem::None) {
                end(prepared.problem, prepared.error);
            } else if (indexed && !asks) {
                findInIndex({});
            } else if (!asks) {
                endWith({m_query, nullptr, false, IndexProblem::None, {}});
            } else {
                m_question.ask(prepared.command);
            }
        }, Qt::QueuedConnection);
    });
}

void SearchController::answered(const QByteArray &output) {
    if (has(m_query, SearchChip::Person))
        findRanked(output);
    else
        findInIndex(output);
}

query::Filters SearchController::filters() const {
    query::Filters filters;
    filters.library = m_library;
    if (const SearchChip *date = m_query.date()) {
        filters.from = dateOf(date->firstDay);
        filters.to = dateOf(date->lastDay);
    }
    return filters;
}

void SearchController::findInIndex(const QByteArray &described) {
    query::IndexSearch wanted;
    wanted.words = quoted(m_query);
    if (wanted.words.isEmpty())
        wanted.minScore = kMinDescriptionScore;
    const bool ranked = !m_query.text.isEmpty();
    m_pool.start([this, generation = m_generation.load(), ranked, filters = filters(), wanted, described, paths = m_paths]() mutable {
        QString error;
        query::Matches matches;
        IndexReader index(paths.dataDir);
        index.setStop([this, generation] { return generation != m_generation; });
        query::Catalog catalog(paths.dataDir, paths.cacheDir);
        if (index.open(!wanted.words.isEmpty()) && (!ranked || index.describedVector(described, &wanted.vector)) && catalog.open(&error))
            matches = catalog.match(filters, index, wanted, ranked ? kMaxRanked : std::numeric_limits<int>::max(), &error);
        if (!index.failure().code.isEmpty()) {
            QMetaObject::invokeMethod(this, [this, generation, failure = index.failure()] {
                if (generation == m_generation)
                    end(indexProblemOf(failure.code), failure.message);
            }, Qt::QueuedConnection);
            return;
        }
        showHits(generation, matches, ranked, false, error);
    });
}

void SearchController::findRanked(const QByteArray &answer) {
    const bool ranked = !m_query.text.isEmpty();
    query::Ranking ranking;
    ranking.json = answer;
    ranking.byDate = !ranked;
    if (ranked && !has(m_query, SearchChip::Words))
        ranking.minScore = kMinDescriptionScore;
    m_pool.start([this, generation = m_generation.load(), ranked, filters = filters(), ranking, paths = m_paths] {
        QString error;
        query::Matches matches;
        query::Catalog catalog(paths.dataDir, paths.cacheDir);
        if (catalog.open(&error))
            matches = catalog.match(filters, ranking, &error);
        if (ranked && matches.photos.size() > kMaxRanked)
            matches.photos.resize(kMaxRanked);
        // On every photo, when it is so. A quote inside a string would have a backslash before it.
        showHits(generation, matches, ranked, ranking.json.contains("\"person_weak\":"), error);
    });
}

void SearchController::showHits(int generation, const query::Matches &matches, bool ranked, bool weak, const QString &error) {
    QJsonArray keys;
    for (const query::Matches::Match &photo : matches.photos)
        keys << QJsonArray{photo.source, photo.id};
    const auto hits = std::make_shared<const SearchHits>(SearchHits{QJsonDocument(keys).toJson(QJsonDocument::Compact), ranked});
    QMetaObject::invokeMethod(this, [this, generation, hits, capped = ranked && matches.total > kMaxRanked, weak, error] {
        if (generation != m_generation)
            return;
        if (!error.isEmpty())
            end(IndexProblem::Failed, error);
        else
            endWith({m_query, hits, capped, IndexProblem::None, {}, weak});
    }, Qt::QueuedConnection);
}

void SearchController::end(IndexProblem problem, const QString &detail) {
    if (problem == IndexProblem::Failed || problem == IndexProblem::NoRuntime)
        emit logged(QStringLiteral("Search failed: %1").arg(detail));
    SearchResult result{m_query, std::make_shared<const SearchHits>(), false, problem, {}};
    if (problem == IndexProblem::NoPicture) {
        // The worker names the first one without; with several people it can be any of them.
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
        start(result.query.text, result.query.chips);
        return;
    }
    result.library = m_library;
    m_found = std::make_shared<const SearchResult>(std::move(result));
    emit found(SearchResultPtr(m_found)); // a copy: whoever gets it may stop this
}

} // namespace chitra
