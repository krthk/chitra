// The search field's other half (#465): reads what was typed, finds the photos in the
// catalog and the image index, and hands them to Backend to show. Everything slow is off the GUI
// thread: reading both on a thread of its own, and in the worker process the model that a description
// needs, and the faces of a search for people. Created when the field is first used.
//
// One search runs at a time. A newer one, or anything that makes its answer unwanted, stops it,
// and what still arrives from it is dropped.

#pragma once

#include <QObject>
#include <QStringList>
#include <QThreadPool>
#include <QVariantList>

#include <atomic>
#include <functional>
#include <optional>

#include "catalogquery.h"
#include "indexquestion.h"
#include "searchquery.h"
#include "types.h"

namespace chitra {

class SearchController : public QObject {
    Q_OBJECT
    // What is searched for: [{"kind": "person"|"date"|"words", "label"}], and the description.
    Q_PROPERTY(QVariantList chips READ chips NOTIFY queryChanged)
    Q_PROPERTY(QString text READ text NOTIFY queryChanged)
    Q_PROPERTY(bool running READ isRunning NOTIFY runningChanged)
    // The photos on screen are from a search of another library, and the right ones on their way.
    Q_PROPERTY(bool outdated READ isOutdated NOTIFY resultChanged)
    // About the photos on screen: ranked, capped, and why there are none ("" when none match).
    Q_PROPERTY(bool ranked READ isRanked NOTIFY resultChanged)
    Q_PROPERTY(bool capped READ isCapped NOTIFY resultChanged)
    Q_PROPERTY(QString problem READ problem NOTIFY resultChanged)
    Q_PROPERTY(QString problemPerson READ problemPerson NOTIFY resultChanged)
    // Whether they were found by someone's face: "" (no), "likely", or "unsure" when no match is good.
    Q_PROPERTY(QString byFace READ byFace NOTIFY resultChanged)

public:
    // How many ranked photos are shown at most: every indexed photo has a score, and further down
    // they have less to do with the description.
    static constexpr int kMaxRanked = 200;

    SearchController(const IndexQuestion::Paths &paths, QObject *parent = nullptr);
    ~SearchController() override;

    void setLibrary(Library library);
    // The catalog's named people when the caller holds them as the catalog has them now, and
    // nothing otherwise: a search then reads them from the catalog itself. Asked on the GUI
    // thread as each search starts, so a name that sync just brought is never missed.
    using Named = std::function<std::optional<QVector<NamedPerson>>()>;
    void setNamedSource(Named named) { m_named = std::move(named); }

    QVariantList chips() const;
    QString text() const { return m_query.text; }
    bool isRunning() const { return m_running; }
    // Their keys were filtered, and the best ones chosen, for the library of then.
    bool isOutdated() const {
        return m_shown && m_shown->hits && m_shown->problem == IndexProblem::None && m_shown->library != m_library;
    }
    bool isRanked() const { return m_shown && m_shown->hits && m_shown->hits->ranked; }
    bool isCapped() const { return m_shown && m_shown->capped; }
    QString problem() const;
    QString byFace() const;
    QString problemPerson() const { return m_shown ? m_shown->person : QString(); }

    // Enter: what is typed, with the chips there are. Nothing at all leaves the search.
    Q_INVOKABLE void run(const QString &text);
    Q_INVOKABLE void removeChip(int index, const QString &text); // and searches for the rest
    // Backspace before the text: the last chip as the words it came from. They stay words, not
    // a chip again, for as long as they stand in the text.
    Q_INVOKABLE QString takeLastChipAsText();

    // The photos of one person in People, whose name others may share.
    void openPerson(const QString &personId, const QString &name);

    // The same search again: the library it is held to changed.
    void rerun();
    // Once more when the search that runs has ended: what it reads has changed.
    void runAgain() { m_again = m_running; }
    // The grid shows this now (null: no search), so the field does too. Stops what is running.
    void show(SearchResultPtr result);
    // Stops a running search, and the field goes back to what the grid shows.
    void cancel();

signals:
    void queryChanged();
    void runningChanged();
    void resultChanged();
    void superseded(); // the query changed: photos found before are no longer wanted
    // Still running until show() says the grid has it.
    void found(const chitra::SearchResultPtr &result);
    void emptied(); // Enter with nothing to search for
    void logged(const QString &line);

private:
    void start(const QString &text, const QVector<SearchChip> &chips);
    void stop();
    void setQuery(const SearchQuery &query);
    void setRunning(bool running);
    void answered(const QByteArray &output);
    void findInIndex(const QByteArray &described); // what the worker made of the description, if there is one
    void findRanked(const QByteArray &ranking);    // what it found for a search with people
    // On m_pool's thread.
    void showHits(int generation, const query::Matches &matches, bool ranked, bool weak, const QString &error);
    query::Filters filters() const;
    void end(IndexProblem problem, const QString &detail = {});
    void endWith(SearchResult result);

    const IndexQuestion::Paths m_paths;
    Library m_library = Library::Both;
    Named m_named;
    SearchQuery m_query;   // in the field
    QStringList m_plain;   // words turned back into text
    SearchResultPtr m_shown;
    bool m_running = false;
    bool m_again = false;
    SearchResultPtr m_found; // told with found(), and not shown yet
    std::atomic<int> m_generation = 0; // changed on the GUI thread only
    IndexQuestion m_question;
    QThreadPool m_pool; // one thread
};

} // namespace chitra
