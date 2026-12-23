#include "searchcontroller.h"

#include <QCoreApplication>
#include <QDate>
#include <QJsonArray>
#include <QJsonDocument>
#include <QJsonObject>
#include <QLocale>
#include <QProcess>

#include <algorithm>
#include <limits>
#include <utility>

#include "catalogquery.h"

namespace chitra {

namespace {

// How many of the best photos to ask the index for. More than are shown, as some may have been
// hidden or deleted since it was built; far more when only one library's count, which the
// worker can't tell apart (as `chitra search` does).
constexpr int kAsked = 1000;
constexpr int kAskedForOneLibrary = 50000;

QDate dateOf(int localDay) {
    return QDate(localDay / 10000, localDay / 100 % 100, localDay % 100);
}

// The index's part of the question; empty when a date alone answers it.
QStringList question(const SearchQuery &query, int asked) {
    QStringList phrases, args;
    for (const SearchChip &chip : query.chips) {
        if (chip.kind == SearchChip::Words)
            phrases << QLatin1Char('"') + chip.label + QLatin1Char('"');
        else if (chip.kind == SearchChip::Person && chip.names.size() == 1)
            args << QStringLiteral("--person=") + chip.names.first();
        else if (chip.kind == SearchChip::Person)
            args << QStringLiteral("--person") << chip.names;
    }
    if (!phrases.isEmpty())
        args << QStringLiteral("--ocr=") + phrases.join(QLatin1Char(' '));
    if (!query.text.isEmpty())
        args << QStringLiteral("--text=") + query.text << QStringLiteral("--top") << QString::number(asked);
    if (args.isEmpty())
        return {};
    if (const SearchChip *date = query.date()) {
        args << QStringLiteral("--from=") + dateOf(date->firstDay).toString(Qt::ISODate)
             << QStringLiteral("--to=") + dateOf(date->lastDay).toString(Qt::ISODate);
    }
    return QStringList{QStringLiteral("query"), QStringLiteral("--json")} + args;
}

SearchProblem problemOf(const QString &code) {
    if (code == QLatin1String("index_missing") || code == QLatin1String("model_missing"))
        return SearchProblem::NoIndex;
    if (code == QLatin1String("index_mismatch"))
        return SearchProblem::OtherVersion;
    if (code == QLatin1String("ocr_missing"))
        return SearchProblem::NoText;
    if (code == QLatin1String("faces_missing"))
        return SearchProblem::NoFaces;
    if (code == QLatin1String("no_face_crops"))
        return SearchProblem::NoPicture;
    if (code == QLatin1String("unknown_person")) // renamed since the name was read: nobody matches
        return SearchProblem::None;
    return SearchProblem::Failed;
}

} // namespace

SearchController::SearchController(const Paths &paths, QObject *parent) : QObject(parent), m_paths(paths) {
    m_pool.setMaxThreadCount(1);
    m_pool.setExpiryTimeout(1000);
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
    switch (m_shown ? m_shown->problem : SearchProblem::None) {
    case SearchProblem::None: return {};
    case SearchProblem::NoIndex: return QStringLiteral("no-index");
    case SearchProblem::OtherVersion: return QStringLiteral("other-version");
    case SearchProblem::NoText: return QStringLiteral("no-text");
    case SearchProblem::NoFaces: return QStringLiteral("no-faces");
    case SearchProblem::NoPicture: return QStringLiteral("no-picture");
    case SearchProblem::NoUv: return QStringLiteral("no-uv");
    case SearchProblem::NoRuntime: return QStringLiteral("no-runtime");
    case SearchProblem::SampleLibrary: return QStringLiteral("sample-library");
    case SearchProblem::Failed: break;
    }
    return QStringLiteral("failed");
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

void SearchController::rerun() {
    if (m_shown)
        start(m_shown->query.text, m_shown->query.chips);
}

void SearchController::show(SearchResultPtr result) {
    stop();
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
    if (QProcess *worker = std::exchange(m_worker, nullptr)) {
        // SIGTERM, which uv passes on; nobody waits for it. SIGKILL would leave the worker behind.
        worker->disconnect(this);
        worker->setParent(QCoreApplication::instance());
        connect(worker, &QProcess::finished, worker, &QObject::deleteLater);
        worker->terminate();
    }
    setRunning(false);
}

void SearchController::start(const QString &text, const QVector<SearchChip> &chips) {
    stop();
    emit superseded();
    const int generation = m_generation;
    m_plain.removeIf([&](const QString &words) { return !text.contains(words); });
    setRunning(true);
    m_pool.start([this, generation, text, chips, plain = m_plain, library = m_library, paths = m_paths] {
        QStringList names;
        QString error;
        query::Catalog catalog(paths.dataDir, paths.cacheDir);
        if (catalog.open(&error)) {
            const QJsonArray people = catalog.people(false, &error).value(QStringLiteral("people")).toArray();
            for (const QJsonValue &person : people) {
                if (person[QStringLiteral("pet")].toBool())
                    continue; // nobody finds pets by their face: the name is a word like any other
                names << person[QStringLiteral("name")].toString();
            }
        }
        const SearchQuery query = parseSearch(text, chips, names, QLocale(), QDate::currentDate().year(), plain);

        const QStringList arguments = question(query, library == Library::Both ? kAsked : kAskedForOneLibrary);
        SearchProblem problem = SearchProblem::None;
        indexworker::Command command;
        if (!error.isEmpty()) {
            problem = SearchProblem::Failed;
        } else if (!arguments.isEmpty() && paths.sampleLibrary) {
            problem = SearchProblem::SampleLibrary;
        } else if (!arguments.isEmpty() && !indexworker::hasIndex(paths.dataDir)) {
            problem = SearchProblem::NoIndex;
        } else if (!arguments.isEmpty()) {
            command = indexworker::command(arguments, paths.dataDir, paths.cacheDir, /*offline=*/true);
            if (command.problem == indexworker::Command::Problem::NoUv) {
                problem = SearchProblem::NoUv;
            } else if (command.problem != indexworker::Command::Problem::None) {
                problem = SearchProblem::Failed;
                error = QStringLiteral("could not find chitra_index.py");
            }
        }
        QMetaObject::invokeMethod(this, [this, generation, query, problem, error, command, asks = !arguments.isEmpty()] {
            if (generation != m_generation)
                return;
            setQuery(query);
            if (query.isEmpty()) {
                setRunning(false);
                emit emptied();
            } else if (problem != SearchProblem::None) {
                end(problem, error);
            } else if (!asks) {
                endWith({m_query, nullptr, false, SearchProblem::None, {}});
            } else {
                ask(generation, command);
            }
        }, Qt::QueuedConnection);
    });
}

void SearchController::ask(int generation, const indexworker::Command &command) {
    m_worker = new QProcess(this);
    indexworker::prepare(*m_worker, command);
#if QT_VERSION >= QT_VERSION_CHECK(6, 6, 0)
    // Without copying this process's page tables first: starting takes the GUI thread 0.1 ms.
    QProcess::UnixProcessParameters how = m_worker->unixProcessParameters();
    how.flags |= QProcess::UnixProcessFlag::UseVFork;
    m_worker->setUnixProcessParameters(how);
#endif
    connect(m_worker, &QProcess::finished, this, [this, generation, worker = m_worker] { answered(generation, worker); });
    connect(m_worker, &QProcess::errorOccurred, this, [this, worker = m_worker](QProcess::ProcessError error) {
        if (error != QProcess::FailedToStart)
            return; // finished() follows
        m_worker = nullptr;
        worker->deleteLater();
        end(SearchProblem::Failed, worker->errorString());
    });
    m_worker->start();
}

void SearchController::answered(int generation, QProcess *worker) {
    if (generation != m_generation)
        return;
    m_worker = nullptr;
    worker->deleteLater();
    QByteArray output = worker->readAllStandardOutput();
    if (worker->exitStatus() != QProcess::NormalExit || worker->exitCode() != 0) {
        const QJsonObject failure = QJsonDocument::fromJson(output).object().value(QStringLiteral("error")).toObject();
        if (!failure.isEmpty()) {
            end(problemOf(failure.value(QStringLiteral("code")).toString()), failure.value(QStringLiteral("message")).toString());
            return;
        }
        // uv exits with 1 or 2 when it can't start the script: offline, for want of the runtime.
        const bool uv = worker->exitStatus() == QProcess::NormalExit && (worker->exitCode() == 1 || worker->exitCode() == 2);
        end(uv ? SearchProblem::NoRuntime : SearchProblem::Failed,
            QString::fromUtf8(worker->readAllStandardError()).trimmed().section(QLatin1Char('\n'), -1));
        return;
    }

    const bool ranked = !m_query.text.isEmpty();
    query::Filters filters;
    filters.library = m_library;
    if (const SearchChip *date = m_query.date()) {
        filters.from = dateOf(date->firstDay);
        filters.to = dateOf(date->lastDay);
    }
    query::Ranking ranking;
    ranking.json = std::move(output);
    ranking.byDate = !ranked;
    ranking.asked = !ranked ? std::numeric_limits<qint64>::max() : m_library == Library::Both ? kAsked : kAskedForOneLibrary;
    m_pool.start([this, generation, ranked, filters, ranking, paths = m_paths] {
        QString error;
        query::Matches matches;
        query::Catalog catalog(paths.dataDir, paths.cacheDir);
        if (catalog.open(&error))
            matches = catalog.match(filters, ranking, &error);
        const bool capped = ranked && (matches.capped || matches.photos.size() > kMaxRanked);
        if (ranked && matches.photos.size() > kMaxRanked)
            matches.photos.resize(kMaxRanked);
        QJsonArray keys;
        for (const query::Matches::Match &photo : std::as_const(matches.photos))
            keys << QJsonArray{photo.source, photo.id};
        const auto hits = std::make_shared<const SearchHits>(SearchHits{QJsonDocument(keys).toJson(QJsonDocument::Compact), ranked});
        QMetaObject::invokeMethod(this, [this, generation, hits, capped, error] {
            if (generation != m_generation)
                return;
            if (!error.isEmpty())
                end(SearchProblem::Failed, error);
            else
                endWith({m_query, hits, capped, SearchProblem::None, {}});
        }, Qt::QueuedConnection);
    });
}

void SearchController::end(SearchProblem problem, const QString &detail) {
    if (problem == SearchProblem::Failed || problem == SearchProblem::NoRuntime)
        emit logged(QStringLiteral("Search failed: %1").arg(detail));
    SearchResult result{m_query, std::make_shared<const SearchHits>(), false, problem, {}};
    if (problem == SearchProblem::NoPicture) {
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
    result.library = m_library;
    emit found(std::make_shared<const SearchResult>(std::move(result)));
}

} // namespace chitra
