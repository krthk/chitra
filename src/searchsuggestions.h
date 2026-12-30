// The shelf under the search field (#697): people, places, years and recent searches to pick from, and the
// months and days of the date picker, for the chips in the field. Counted from the catalog and the image index
// on a thread of its own when the shelf opens (`active`) and while it is open whenever the chips change. A change to the
// catalog or the index only marks the lists old: they are counted again when it next opens (#738), and until new lists
// are there the old ones stay. SearchController makes it when the shelf first asks for it, and picking from it is
// SearchController's (pickPerson() and the like). Main thread.
//
// Every "cover" and "face" is an image URL for an Image's source, or "" when there is none. A cover is the best photo
// of its group (#843), and has "focusX" and "focusY" beside it: the point to keep in sight where it is cropped, 0 to 1,
// the middle (0.5) when not known. Days are local days
// as numbers, yyyymmdd (20251231), as SearchController.pickDates() takes them.

#pragma once

#include <QObject>
#include <QSet>
#include <QThreadPool>
#include <QVariantList>
#include <QVector>

#include <atomic>
#include <functional>
#include <map>
#include <memory>
#include <optional>

#include "catalogquery.h"
#include "indexquestion.h"
#include "searchquery.h"
#include "types.h"

namespace chitra {

class SearchSuggestions : public QObject {
    Q_OBJECT
    // Set while the shelf or the date picker is on screen: only then do the lists follow the chips.
    Q_PROPERTY(bool active READ isActive WRITE setActive NOTIFY activeChanged)
    // The lists are those of the chips in the field now, with the places named (setNames()), though maybe of the
    // catalog before a change. While false they are still those of other chips (empty at first), and new ones are on
    // their way: show the old ones, or nothing at first, rather than half of either.
    Q_PROPERTY(bool ready READ isReady NOTIFY readyChanged)
    // [{"name", "face", "photos", "together"}]. Without a person chip: everyone named in some of the photos of the
    // chips, in the order of the whole library (those in most of its photos first), whatever the chips. With person
    // chips ("together" is true): those in photos with all of them, and the other chips, by how many such photos they
    // share; the chosen are left out. "photos" counts the photos of the chips the person is in; -1 when the image
    // index can't say, and then "together" is false: for everyone without the index, and then everyone named is
    // listed, by name; or for one with no reference picture to go by, who is listed but with person chips. Pets are
    // never listed: their names are words.
    Q_PROPERTY(QVariantList people READ people NOTIFY changed)
    // The face of the person chosen last, for the tiles of those in photos with them (`together`); "" without one.
    Q_PROPERTY(QString chosenFace READ chosenFace NOTIFY chosenFaceChanged)
    // [{"id", "label", "photos", "cover"}]: countries and states, those with most photos in the whole library first
    // whatever the chips (Q63: they stay put); "id" is for pickPlace(). All of them, for what is typed to find any:
    // the shelf shows as many as fit. A place that has every photo of the chips narrows nothing and is left out, and
    // so is a state that has all of its country's. Empty when a place is chosen: the shelf offers one, though two can
    // be typed.
    // Without the image index, the places and dates of what the chips but the people find, and "photos" -1 in
    // these lists, `months` and `days`: the people's photos can't be known.
    Q_PROPERTY(QVariantList places READ places NOTIFY changed)
    // The last word typed in the field, for `towns`.
    Q_PROPERTY(QString typed READ typed WRITE setTyped NOTIFY typedChanged)
    // The towns photos are named after (#744) with a word that `typed` starts, as the shelf matches names, as `places`
    // lists a place, and "town", the name for pickTown(): the kMaxTowns with most photos in the whole library,
    // whatever the chips (Q63). The label is the field's: a town with a place's name has where it is ("Tokyo, Japan").
    // Counted the first time something is typed for these chips, as there can be thousands; until a count of other
    // chips or another catalog is here, those of the last. None with nothing typed, or when a place is chosen.
    // After them, while there are fewer: towns that no photo is named after, but some of the chips were taken near (#894),
    // the farthest reaching first, with "Near Buellton" as the label, and "lat" and "lon" for pickNearTown() instead of "town".
    // Before them all: the groups of countries or states (Europe, England), with an "id" for pickPlace(), with most
    // photos in the whole library first. Not in `places`, which the shelf shows with nothing typed.
    Q_PROPERTY(QVariantList towns READ towns NOTIFY townsChanged)
    // What was perhaps meant, when no name starts with what is typed: the kMaxGuesses closest people, places and towns,
    // a typo or two away. As in the other lists, with "kind", "person" or "place", and "guess": the word of the name,
    // as folded() has it, that the word typed stands for.
    Q_PROPERTY(QVariantList guesses READ guesses NOTIFY townsChanged)
    // [{"year", "label", "firstDay", "lastDay", "photos", "cover"}], newest first; "label" is the year in the language's digits. Empty when a date is chosen, or when every
    // photo with a date is in one year.
    Q_PROPERTY(QVariantList years READ years NOTIFY changed)
    // For the date picker, of the photos of every chip but the date, so that another can be chosen:
    // [{"firstDay", "lastDay", "year", "month" (1-12), "label", "photos", "cover"}], each month with photos,
    // oldest first. The label is the month's name, with its year on the first month of each year in the list.
    Q_PROPERTY(QVariantList months READ months NOTIFY changed)
    // [{"firstDay", "lastDay", "photos"}]: the whole library's time, whatever the chips, from its first month with
    // photos to its last, oldest first, for the timeline under the picker: each month, also those without photos (0);
    // but more than a year without any is one bar, and of more than kMaxBars bars, neighbours are one. Of the last
    // count without chips, which may be of the catalog before a sync.
    Q_PROPERTY(QVariantList bars READ bars NOTIFY changed)
    // [{"firstDay", "lastDay", "label", "name", "photos", "cover"}]: each day with photos in what loadDays() asked
    // for, oldest first, of the same photos as `months`. "label" is the day of the month, "name" the day with its
    // month ("Sep 12"), and its year on the first day of each year in the list ("Jan 1, 2026").
    Q_PROPERTY(QVariantList days READ days NOTIFY daysChanged)
    // [{"label", "cover", "chips", "index", "names"}]: searches that found photos, newest first, at most 12, kept between runs.
    // While active they are those there were when it became so, but the search then shown, and lose only what
    // forgetRecent() removes: a tile doesn't move under the pointer. "index" is what forgetRecent() and recent() take.
    // "label" lists their chips and description, and "names" has each; "chips" is how many chips there were. Each count
    // checks the pictures: one hidden or deleted since goes (""). One in the other library than that chosen shows none
    // until it is chosen again, and is kept.
    Q_PROPERTY(QVariantList recents READ recents NOTIFY recentsChanged)

public:
    static constexpr int kMaxRecents = 12;
    static constexpr int kMaxTowns = 8;
    static constexpr int kMaxGuesses = 3;
    static constexpr int kMaxBars = 480; // forty years of months: the timeline is a few hundred pixels wide

    SearchSuggestions(const IndexQuestion::Paths &paths, QObject *parent = nullptr);
    ~SearchSuggestions() override;

    bool isActive() const { return m_active; }
    void setActive(bool active);
    bool isReady() const { return m_ready; }
    QVariantList people() const { return m_people; }
    QString chosenFace() const { return m_chosenFace; }
    QVariantList places() const { return m_places; }
    QVariantList years() const { return m_years; }
    QVariantList months() const { return m_months; }
    QVariantList bars() const { return m_bars; }
    QVariantList days() const { return m_days; }
    QVariantList recents() const;
    QVariantList towns() const { return m_foundTowns; }
    QVariantList guesses() const { return m_guesses; }
    QString typed() const { return m_typed; }
    void setTyped(const QString &typed);

    // The days of `days`, from one local day to another (a month: its first and last). They follow later counts.
    Q_INVOKABLE void loadDays(int firstDay, int lastDay);
    Q_INVOKABLE void forgetRecent(int index);
    Q_INVOKABLE QString folded(const QString &text) const; // foldWords(): how the shelf compares names too

    // From SearchController.
    void setChips(const QVector<SearchChip> &chips);
    void setText(const QString &text) { m_text = text; } // the description beside them
    void setLibrary(Library library);
    void setNamed(const QVector<NamedPerson> &named);
    // For places by their region; null: not read yet, and the lists aren't ready until they are. None could be read:
    // empty names, and no place is offered. During a count the lists take them with its answer.
    void setNames(std::shared_ptr<const SearchNames> names);
    // The catalog changed (a sync's batch): the lists are only marked old, and nothing on screen changes. The shelf
    // counts again when it next opens, as SearchController reads the names again: the old lists stay until both are here.
    void catalogChanged();
    // The same for the index, which may count the people of the whole library otherwise: their order too.
    void indexChanged();
    // What a search found photos for. `cover`: a photo it found, as "source|id". Unless
    // it is the best match of a description, the best photo that the count for the same chips finds takes its place.
    // From an empty field to the next (endSearch()), a search that only narrows the one remembered before (all its
    // chips, no other place beside its places, and its description or a longer one) takes its place.
    void remember(const SearchQuery &query, const QString &cover, const PhotoLook &look = {}); // look: the cover's
    void endSearch();
    // The library was removed: nothing of it stays, here or in settings.ini.
    void forgetLibrary();
    // The same for settings.ini alone, when no shelf was made in this run: never on the GUI thread, and before a shelf
    // made afterwards reads it.
    static void forgetRecents(const QString &dataDir);
    struct Recent {
        SearchQuery query;
        QString cover;
        qint8 focusX = -1; // the cover's, as PhotoLook has it
        qint8 focusY = -1;
    };
    const Recent *recent(int index) const;
    // For tests: whether a count runs on its thread or its answer is still to come (#758), and how many were begun.
    bool isCounting() const { return m_counting || m_pool.activeThreadCount() > 0; }
    int countsBegun() const { return m_countsBegun; }

signals:
    void activeChanged();
    void chosenFaceChanged();
    void readyChanged();
    void typedChanged();
    void townsChanged();
    void changed();
    void daysChanged();
    void recentsChanged();
    void forgotten(); // forgetLibrary(): whatever was kept of the lists goes too
    void logged(const QString &line);

private:
    // A bar of the timeline.
    struct Bar {
        int firstDay = 0, lastDay = 0;
        qint64 photos = 0;
    };
    // What a count found, for the chips it was for.
    struct Answer {
        query::Shelf all;     // of every chip
        query::Shelf undated; // of every chip but the date: the same as `all` without one
        QVector<Bar> bars;    // of `undated`, made with it on the counting thread
        bool counted = false; // the people of `all` were counted
        bool guessed = false; // without the index: of the chips but the people, so their numbers aren't those of the search
        QStringList checkedCovers;   // of the recent searches, as "source|id"
        QSet<QString> visibleCovers; // those of them neither hidden nor deleted
        QSet<QString> libraryCovers; // and of those, the ones in the library counted
    };
    struct Town {
        QString name;
        QString words; // its name by foldWords()
        qint64 inWhole = 0; // photos in the whole library
        query::Shelf::Group group; // of the chips
    };
    // On the counting thread: the towns of the chips but those with all `total` of their photos, in the order of
    // the whole library.
    static std::vector<Town> countTowns(const QVector<SearchChip> &chips, Library library, bool guessed, qint64 total,
                                        const IndexQuestion::Paths &paths, const std::function<bool()> &stop, QString *error);
    // On the counting thread: Catalog::shelf() of the chips' people and words with these filters.
    static query::Shelf countPlaces(const QVector<SearchChip> &chips, const query::Filters &filters, query::ShelfPlaces places, bool guessed,
                                    const IndexQuestion::Paths &paths, const std::function<bool()> &stop, QString *error);
    struct NearCount {
        SearchChip town;
        query::Shelf::Group group;
        std::shared_ptr<const Answer> answer; // of its chips
    };
    // Adds tiles of these towns until there are `most`, and counts those it lacks. Second: the tile's "guess", or "".
    void findNearTowns(const QVector<std::pair<SearchChip, QString>> &towns, qsizetype most, QVariantList *found);
    QVariantMap townTile(const Town &town) const; // empty: the field can't read it
    QVariantList findGroups(const QString &word) const;
    QVariantList findGuesses(const QString &word) const;
    const Answer &wholeAnswer() const; // of the whole library, for the order of people and places (Q63)
    void startNearCount(const QVector<SearchChip> &towns);
    void findTowns(); // `towns`, of what is typed and the answer now
    void startTownCount();
    static QVector<Bar> barsOf(const std::map<int, query::Shelf::Group> &days); // `bars`
    // On the counting thread: what the chips find, or nothing and *error.
    static std::shared_ptr<Answer> count(const QVector<SearchChip> &chips, Library library, const IndexQuestion::Paths &paths,
                                         const std::function<bool()> &stop, QString *error);
    void refresh(); // the chips or the library changed: what is counted now is for nothing
    void outdate(); // the catalog or the index changed
    void stopCount();
    void startCount();
    void take(std::shared_ptr<const Answer> answer);
    void rebuild();
    void findChosenFace();
    void rebuildDays();
    void setReady(bool ready);
    void loadRecents();
    bool publishRecents(); // m_listed from m_recents: whether it changed
    void addRecent(const Recent &recent);
    bool takeBestCover(Recent &recent) const; // from the count, if it is of its chips: whether it changed
    void saveRecents();

    const IndexQuestion::Paths m_paths;
    Library m_library = Library::Both;
    QVector<SearchChip> m_chips;
    QVector<NamedPerson> m_named;
    std::shared_ptr<const SearchNames> m_names;
    bool m_namesOld = false;      // the catalog changed since they came
    bool m_waitsForNames = false; // and the shelf opened since, which has them read again: the lists wait for them
    bool m_active = false;
    bool m_ready = false;
    bool m_outdated = true; // the lists aren't those of the chips and the library now
    bool m_old = false;     // the catalog or the index changed since they were counted, or the count failed
    std::shared_ptr<const Answer> m_answer;
    std::shared_ptr<const Answer> m_unchosen; // the answer without chips, kept until the catalog or the index changes
    // The last answer without chips, also of an older catalog: the order people and places keep (Q63).
    std::shared_ptr<const Answer> m_order;
    int m_indexEpoch = 0, m_orderEpoch = 0; // one more for each change to the index; that of m_order's count
    bool m_counting = false; // a count of these chips runs
    QVariantList m_people, m_places, m_years, m_months, m_bars, m_days;
    QString m_typed;
    QString m_text; // the description in the field
    std::vector<Town> m_towns;
    std::shared_ptr<const Answer> m_townsOf;       // the answer m_towns were counted for
    std::shared_ptr<const Answer> m_townsCounting; // and the one they are being counted for
    static constexpr int kMaxNearCounts = 8 * query::kMaxNear; // eight batches
    QVector<NearCount> m_near; // the last ones counted
    bool m_nearCounting = false;
    std::shared_ptr<const Answer> m_nearFailed; // the last count of them failed for this one
    QVariantList m_foundTowns, m_guesses;
    QString m_chosenFace;
    int m_firstDay = 0, m_lastDay = -1; // of `days`
    QVector<Recent> m_recents;
    QVector<Recent> m_listed; // as recents() has them
    bool m_recentsLoaded = false;
    QVector<Recent> m_early; // remembered before the others were read
    std::optional<SearchQuery> m_saved; // remembered by the search under way
    int m_recentsEpoch = 0; // a read of settings.ini begun before forgetLibrary() is for nothing
    int m_catalogEpoch = 0; // one more for each change to the catalog
    QSet<QString> m_libraryCovers; // the recent searches' covers known to be in the library chosen, when it is one
    std::atomic<int> m_generation = 0; // changed on the main thread only
    int m_countsBegun = 0;
    QThreadPool m_pool; // one thread, for counts; settings.ini has another, never behind a count
};

} // namespace chitra
