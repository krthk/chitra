// The search field's other half (#465): reads what was typed, finds the photos in the
// catalog and the image index, and hands them to Backend to show. Everything slow is off the GUI
// thread: what is typed is read from memory on every keystroke (#566), with names a thread of their own
// gets from the catalog when the field is first typed in, and again once the catalog has changed;
// the photos are found on another, and the model that a description needs is in a process that
// DescriptionHelper keeps. Created when the field is first used.
//
// With setChecking(), what a description found waits once more before it is shown (#994): CheckHelper's model looks at the
// first photos, and those it confirms come first, under a heading of their own.
//
// One search runs at a time. A newer one, or anything that makes its answer unwanted, stops it,
// and what still arrives from it is dropped.
//
// The chips are in groups, as the bar shows them (groupChips()): the photo to be like, people, places, dates, the rest, quoted
// words. People must all be in a photo, and so must every other chip, but places: a photo in any of them
// will do. The shelf under the field (`suggestions`) offers chips to pick, which pick*() add, and searches
// that found photos, which pickRecent() runs again.

#pragma once

#include <QObject>
#include <QStringList>
#include <QThreadPool>
#include <QTimer>
#include <QVariantList>

#include <atomic>
#include <chrono>
#include <functional>
#include <memory>
#include <optional>

#include "catalogquery.h"
#include "indexquestion.h"
#include "searchquery.h"
#include "types.h"
#include "workerhelper.h"

namespace chitra {

class SearchSuggestions;

class SearchController : public QObject {
    Q_OBJECT
    // What is searched for: [{"kind": "person"|"date"|"words"|"place"|"album"|"kind"|"camera"|"similar", "label"}], and the
    // description.
    // "No location" is a place chip (SearchChip::kNoLocation).
    // A date also has its "firstDay" and "lastDay" (yyyymmdd), and "similar" the photo ("photo", as "source|id").
    Q_PROPERTY(QVariantList chips READ chips NOTIFY queryChanged)
    Q_PROPERTY(QString text READ text NOTIFY queryChanged)
    // How what is typed is read, as Enter would search for it: [{"kind", "label", "part"}], in the order
    // typed. "text" is the kind of a description. A part of 0 or more has other readings: turn() it.
    Q_PROPERTY(QVariantList reading READ reading NOTIFY readingChanged)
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
    // A description with a place: how many photos without a location match it too, which showUnlocated() lists (#664).
    Q_PROPERTY(int unlocated READ unlocated NOTIFY resultChanged)
    // The place the description names that no photo is in (#914); "": none.
    Q_PROPERTY(QString absentPlace READ absentPlace NOTIFY resultChanged)
    // How many of the best a check confirmed (#994), which are then a group of their own; -1: it looked at none.
    Q_PROPERTY(int confirmed READ confirmed NOTIFY resultChanged)
    // The shelf's lists (SearchSuggestions), made when first read.
    Q_PROPERTY(QObject *suggestions READ suggestionsObject CONSTANT)

public:
    // How many ranked photos are shown at most: every indexed photo has a score, and further down
    // they have less to do with the description.
    static constexpr int kMaxRanked = 200;
    // How long the photos found wait for their check at most, before they are shown without it.
    static constexpr std::chrono::milliseconds kCheckWait = std::chrono::seconds(6);
    static constexpr int kMostMissed = 2;

    SearchController(const IndexQuestion::Paths &paths, QObject *parent = nullptr);
    ~SearchController() override;

    void setLibrary(Library library);
    // Whether the best matches of a description are checked: only where the reader is ready, and off until told. On again
    // also tries it again after it failed. Off ends its process.
    void setChecking(bool on);
    void setCheckWait(std::chrono::milliseconds wait) { m_checkWait.setInterval(wait); } // for tests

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
    int unlocated() const;
    QString absentPlace() const;
    int confirmed() const { return m_shown ? m_shown->confirmed : -1; }

    QVariantList reading() const;
    Q_INVOKABLE void prepare(); // the field has the keyboard: soon there is something to read
    // The user types, or stopped to (stopReading). Nothing is read until the names are here.
    Q_INVOKABLE void read(const QString &text);
    Q_INVOKABLE void stopReading();
    // The next reading of a part; -1: of the last one. False if there is none.
    Q_INVOKABLE bool turn(int part);

    // Enter: what is typed, with the chips there are. Nothing at all leaves the search.
    Q_INVOKABLE void run(const QString &text);
    Q_INVOKABLE void removeChip(int index, const QString &text); // and searches for the rest
    // Backspace before the text: the last chip as the words it came from. They stay words, not
    // a chip again, for as long as they stand in the text.
    Q_INVOKABLE QString takeLastChipAsText();
    // Another search is typed in place of this one, chips and all. One that still runs goes on, unless it has chips,
    // which would come before what is typed.
    Q_INVOKABLE void startOver();
    // How many chips those three start from: the field's, or a pick's that is not in the field yet.
    Q_INVOKABLE int pickedChips() const { return int(picked().chips.size()); }
    // Their date: {"firstDay", "lastDay"}, or {} without one. Shift and the picker go on from a pick's.
    Q_INVOKABLE QVariantMap pickedDates() const;

    // From the shelf: the chips there are, and the description searched for, with one more, searched for at once
    // as Enter would. `typed`, when the field was typed in since its search: what it has, without the words the pick
    // took; read after the chips, it takes the description's place (the field then shows what is searched for, and
    // calls stopReading()). Left out, the description stays. False when there was nothing to add.
    Q_INVOKABLE bool pickPerson(const QString &name, const QVariant &typed = {}); // a name of suggestions.people
    Q_INVOKABLE bool pickPlace(int id, const QVariant &typed = {});               // an id of suggestions.places
    Q_INVOKABLE bool pickTown(const QString &name, const QVariant &typed = {});   // a town of suggestions.places
    Q_INVOKABLE bool pickNearTown(const QString &name, double lat, double lon, const QVariant &typed = {}); // or one that only has photos near it
    // These days, from one local day (yyyymmdd) to another, in place of the date there is.
    Q_INVOKABLE bool pickDates(int firstDay, int lastDay, const QVariant &typed = {});
    // A recent search of suggestions.recents, again: its chips and description in place of those there are.
    Q_INVOKABLE bool pickRecent(int index);
    // The photos that unlocated counts: the search shown, with "No location" in place of its places.
    Q_INVOKABLE void showUnlocated();
    // The shelf opened, closed or had something picked: for the usage recording (rec::shelf), while one runs.
    Q_INVOKABLE void recordShelf(const QString &action, const QString &detail = {}) const;

    // The photos of one person in People, whose name others may share.
    void openPerson(const QString &personId, const QString &name);
    // Those with all of these people in them: each {id, name}.
    void openTogether(const QVariantList &people);
    // Those most like one photo, by the vectors the index has: no model is asked (#932).
    void openSimilar(const QString &source, const QString &id);
    // Those named after a town, taken on these days (local_day).
    void openTown(const QString &town, int firstDay, int lastDay);

    SearchSuggestions *suggestions();
    QObject *suggestionsObject();
    void setNamed(const QVector<NamedPerson> &named); // the people of the catalog, for the shelf's faces
    // The library was removed: the shelf keeps nothing of it, nor its recent searches. False if no shelf
    // was made in this run (its recent searches in settings.ini are then for the caller to forget).
    bool forgetLibrary();

    // What the catalog and the index are asked for these chips: the filters, and the people and quoted words.
    static query::Filters filtersFor(const QVector<SearchChip> &chips, Library library);
    static query::IndexSearch lookedFor(const QVector<SearchChip> &chips);

    // For tests: whether names are being read on their thread now.
    bool isLoadingNames() const { return m_namesPool.activeThreadCount() > 0; }
    // Names may have come or gone, or (kinds) be in another language.
    void catalogChanged();
    // A build of the image index ended: the shelf's people may be counted otherwise.
    void indexChanged();
    // The grid has the photos of a filter for the view (a result without hits), and this one of them first, as
    // "source|id": there is something to search for again.
    void viewFiltered(const SearchResultPtr &result, const QString &cover);

    // The same search again: the library it is held to changed.
    void rerun();
    // Once more when the search that runs has ended: what it reads has changed.
    void runAgain();
    // The grid shows this now (null: no search), so the field does too. Stops what is running.
    void show(SearchResultPtr result);
    // Stops a running search, and the field goes back to what the grid shows.
    void cancel();

signals:
    void queryChanged();
    void readingChanged();
    void runningChanged();
    void resultChanged();
    void superseded(); // the query changed: photos found before are no longer wanted
    // Still running until show() says the grid has it.
    void found(const chitra::SearchResultPtr &result);
    void emptied(); // Enter with nothing to search for
    void logged(const QString &line);
    void checkingStopped(); // kMostMissed: no search is checked until setChecking() turns it off and on

private:
    void missedChecks(int more);
    void start(const QString &text, QVector<SearchChip> chips);
    void start(SearchQuery query);
    void open(SearchQuery query); // the same, as SearchResult::opened
    void loadNames();
    bool wantsNames() const; // something is typed, or the shelf is open
    void namesLoaded(std::shared_ptr<const SearchNames> names, const QString &error);
    SearchReading readNow(const QString &text, const QVector<SearchChip> &chips) const;
    void setReading(const SearchReading &reading);
    void stop();
    void drop(); // what runs, for the one that takes its place: `running` stays as it is
    void setQuery(const SearchQuery &query);
    void setRunning(bool running);
    void findInIndex(const QByteArray &answer); // what the worker made of the description, if there is one
    // On m_pool's thread.
    void findInCatalog();
    void showHits(int generation, const query::Found &found, bool ranked, const QString &nearbyTown, const QString &error, qsizetype unlocated = 0,
                  const PhotoLook &look = {}, const QString &absentPlace = {});
    query::Filters filters() const { return filtersFor(m_query.chips, m_library); }
    bool pick(SearchQuery query); // searches for it, if it is another
    bool pick(const SearchChip &chip, const QVariant &typed); // what was picked, with this
    const SearchQuery &picked() const; // what the shelf's picks add to
    void end(IndexProblem problem, const QString &detail = {});
    void endWith(SearchResult result);
    void check(SearchResult result); // asks about its first photos, and keeps it until then
    void checked(const QByteArray &answer);
    void showUnchecked(const QString &why); // as they were found: the check failed
    bool mayCheck() const { return m_checking && m_missedChecks < kMostMissed; }
    SearchResult takeUnchecked();

    const IndexQuestion::Paths m_paths;
    Library m_library = Library::Both;
    SearchQuery m_query;   // in the field
    std::optional<SearchQuery> m_picked; // the last pick, searched for and not in the field yet
    QVector<SearchTurn> m_turns; // words read as the user says
    std::optional<QString> m_typed; // while the user types
    SearchReading m_reading;        // of it
    std::shared_ptr<const SearchNames> m_names; // null: not here yet
    bool m_namesOutdated = true;
    bool m_loadingNames = false;
    bool m_shelfReadAgain = false; // names read before a change were read once more for the shelf since it opened
    int m_namesEpoch = 0; // one more each time the library is removed
    struct Waiting {
        QString text;
        QVector<SearchChip> chips;
        bool again = false; // names that were read before a change were read once more
    };
    std::optional<Waiting> m_waiting; // for the names, to search
    SearchResultPtr m_shown;
    bool m_running = false;
    bool m_runsWithChips = false; // or may: they are in the field a little later
    bool m_opened = false; // by open(): what runs
    bool m_again = false;
    SearchResultPtr m_found; // told with found(), and not shown yet
    std::atomic<int> m_generation = 0; // changed on the GUI thread only
    DescriptionHelper m_helper; // starts nothing before the first description
    bool m_checking = false;    // setChecking()
    int m_missedChecks = 0;     // in a row, without an answer: at kMostMissed no search waits for one again
    CheckHelper m_checker{this}; // starts nothing before a description is checked
    std::optional<indexworker::Command> m_checkCommand; // the search that runs is to be checked, with this
    std::optional<SearchResult> m_unchecked;            // what it found, while it is
    QTimer m_checkWait;                                 // runs only then
    qint64 m_checkBegan = 0;                            // rec::now()
    QVector<NamedPerson> m_named;
    std::unique_ptr<SearchSuggestions> m_suggestions; // null until the shelf asks for it, or there is a search to remember; a child
    QThreadPool m_pool; // one thread
    QThreadPool m_namesPool; // one too, so that no search waits for names it has no use for
};

} // namespace chitra
