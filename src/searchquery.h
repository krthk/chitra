// What the search field holds (#465), and how what the user typed is read (#566): "quoted words" are
// text in photos, a date is a date, a name is the person, place, album, kind or camera called that, a word
// shaped like a file name is one (#929), and what is left describes the picture. Where words can be several of these the user can choose.
// Pure: names and locale are passed in.

#pragma once

#include <QDate>
#include <QHash>
#include <QLocale>
#include <QString>
#include <QStringList>
#include <QVector>

#include <memory>
#include <optional>
#include <utility>
#include <vector>

#include "catalogsnapshot.h"
#include "indexquestion.h"
#include "placedata.h"

namespace chitra {

struct SearchChip {
    enum Kind { Person, Date, Words, Place, Album, MediaType, Camera, Similar, FileName }; // saved with recent searches
    Kind kind = Person;
    QString label;     // as shown: "Anna", "June 2021", "green market"
    QString typed;     // what the user wrote for it, to turn it back into text
    // Person: any of these people, by their full names, or one by id (openPerson). Album: any of these
    // ids, which share the title. Camera: its "make model". Place: its Regions::key(), which outlasts its id, or
    // a town's name; for kNearTown as it is shown, "Springfield, Missouri". FileName: it, as typed. Similar: the photo that the others are
    // compared with, its source and its id.
    QStringList names;
    int firstDay = 0;  // Date: the days it covers, as local_day (yyyymmdd)
    int lastDay = 0;
    int id = 0;        // Place: in Regions, kTown, kNearTown or kNoLocation. MediaType: a MediaKind bit, or kFavorites

    MapTown near{};    // Place, kNearTown: which town, without its name

    static constexpr int kFavorites = 0;
    static constexpr int kTown = -2; // Place: the photos the info panel names after the town (#744)
    // Place: the photos without a location, which no place has (#664). Offered by a search with a place, not typed.
    static constexpr int kNoLocation = -1;

    // Place: the photos taken near a town that none is named after (#894).
    static constexpr int kNearTown = -3;

    bool isNearTown() const { return kind == Place && id == kNearTown; }
    bool isNoLocation() const { return kind == Place && id == kNoLocation; }
    bool sameAs(const SearchChip &other) const { // whatever was typed for it
        return kind == other.kind && names == other.names && firstDay == other.firstDay && lastDay == other.lastDay && id == other.id
            && near == other.near && (kind != Words || label == other.label);
    }
};

// A word as names are compared, without case or accents: "Anna," and "Anna's" are Anna.
QString nameWord(const QString &token);

// The chips in the order the bar shows them (#697): the photo to be like, people, places, dates, then albums, kinds
// and cameras, file names, then quoted words; within a group in the order they came.
void groupChips(QVector<SearchChip> *chips);

// The Date chip for these days (local_day, yyyymmdd): a day, month or year, or a stretch of them, described by
// the largest of those that its ends fit, a stretch with short names ("Dec 2025 – Jan 2026", "Sep 12 – Nov 8, 2025").
// Its `typed` reads back as the same days.
SearchChip dateChip(int firstDay, int lastDay, const QLocale &locale);

// The chip for the photos near a town, as the map has it, with where it is if another has its name.
SearchChip nearTownChip(const MapTown &town, const QString &where);

struct SearchQuery {
    QVector<SearchChip> chips; // all must match
    QString text;              // describes the picture; empty: only exact parts

    bool isEmpty() const { return chips.isEmpty() && text.isEmpty(); }
    const SearchChip *date() const { return first(SearchChip::Date); }
    // The photo that those found are ranked by their likeness to (#932), as a description ranks them.
    const SearchChip *similar() const { return first(SearchChip::Similar); }
    bool isRanked() const { return !text.isEmpty() || similar(); }
    // Without what the rest of it leaves no room for: "No location" beside a place, as no photo is in both, and the
    // photo to be like beside a description, as both would rank.
    SearchQuery settled() const;
    // Dates, favorites and one kind of photo, which every view can be held to: no list of photos needed.
    bool isViewFilter() const;

private:
    const SearchChip *first(SearchChip::Kind kind) const;
};

// The towns near photos that no photo is named after (#894), by name. There can be tens of thousands, so their names
// share two blocks of text and nothing is made of one until it is asked for.
class NearTowns {
public:
    struct Town {
        MapTown town;
        QString where; // see nearTownChip()
    };
    NearTowns() = default;
    explicit NearTowns(const QVector<Town> &towns);

    // Those of that name (nameKey()), the farthest reaching first, and how many words the longest name has.
    QVector<SearchChip> called(const QString &key) const;
    qsizetype longest() const { return m_longest; }
    // Those with a word that this one starts, both folded: at most so many, the farthest reaching first, then by name.
    QVector<SearchChip> starting(const QString &word, qsizetype most) const;
    std::optional<SearchChip> at(const QString &name, double lat, double lon) const;
    // As starting(), but those with a word that this one starts but for a typo or two, the closest first. Second: the
    // word of the name that it is.
    QVector<std::pair<SearchChip, QString>> nearly(const QString &word, qsizetype most) const;

private:
    struct Entry {
        double lat, lon;
        int key;  // where it begins in m_keys, which has each key after a line break, in order
        int name; // in m_names, up to a line break
        float reachKm;
        int where; // in m_wheres; -1: none
    };
    QStringView keyOf(const Entry &entry) const;
    SearchChip chip(const Entry &entry) const;

    std::vector<Entry> m_entries; // by key
    QString m_keys;
    QByteArray m_names; // UTF-8
    QStringList m_wheres;
    qsizetype m_longest = 0;
};

// What can be meant by name, ready to look up on every keystroke.
class SearchNames {
public:
    void addPerson(const QString &name); // whole, or by a first name, which several can share
    // By any of `names`. Words with several meanings are read in the order those were added.
    void add(const QStringList &names, const SearchChip &meaning);
    void setNear(NearTowns towns) { m_near = std::move(towns); }
    // A group of countries or states (Regions::Group), added as the others are.
    struct Group {
        int region;
        QStringList names; // all it is called: "Eastern Asia" for East Asia
        QVector<int> members;
    };
    void addGroup(const Group &group) { m_groups << group; }
    const QVector<Group> &groups() const { return m_groups; }
    // Whether some name has a word that this one, folded, starts.
    bool anyStarts(const QString &word) const;

    // Those near a town come last: such a town is never the first meaning of a word.
    QVector<SearchChip> meanings(const QString &key) const { return m_called.value(key) + m_near.called(key); }
    const NearTowns &near() const { return m_near; }
    qsizetype longest() const { return m_longest; } // in words
    // In scripts without spaces, where a name can be anywhere in a run of characters. Longest first.
    const QStringList &unspaced() const { return m_unspaced; }
    // Whether photos of the library are at or near a place of this name, so that it can be a chip.
    bool hasPlace(const QString &name) const;
    // The Place chip for a Regions id (not a town); none when no photo of the library is there.
    std::optional<SearchChip> place(int region) const;
    // The Place chip of a town photos are named after (#744), by its name; none when none is.
    std::optional<SearchChip> town(const QString &name) const;

private:
    void addUnspaced(const QString &name);
    QHash<QString, QVector<SearchChip>> m_called; // by nameKey()
    QHash<int, SearchChip> m_places; // by region
    QHash<QString, SearchChip> m_towns; // by name
    qsizetype m_longest = 1;
    QStringList m_unspaced;
    QVector<Group> m_groups;
    NearTowns m_near;
};

// What in a description may name a place, the longest first: all of it, or what follows a place's preposition
// ("beach in zurich"), by the rule a town is read by.
QStringList placeNamesIn(const QString &description);

// Words the user reads another way than by default.
struct SearchTurn {
    QString words;   // as typed
    int nth = 0;     // of the places where they stand in the text
    bool plain = true; // they describe the picture, or
    SearchChip meaning; // this
};

struct SearchReading {
    // Words with more than one meaning. The last one is always that they describe the picture.
    struct Part {
        QString words;
        int nth = 0;
        QVector<SearchChip> meanings;
        qsizetype now = 0;     // meanings.size(): they describe the picture
        qsizetype initial = 0; // default reading before any SearchTurn
    };
    // What is searched for, piece by piece in the order typed.
    struct Piece {
        std::optional<SearchChip> chip; // none: `text` describes the picture
        QString text;
        int part = -1; // the one to turn for another reading; of a description, the last in it
    };
    SearchQuery query;
    QVector<Part> parts;
    QVector<Piece> pieces;

    // `turns` with the next meaning of a part.
    QVector<SearchTurn> turned(int part, QVector<SearchTurn> turns) const;
};

// Reads `text` typed after `before`'s chips, which stay; a new date replaces theirs. A date can also be a
// stretch, its ends joined by "–", " - ", "..", or "to" in the app's language or English ("sep – nov 2025"),
// or one of "yesterday", "last week" and the like, which become the days they mean on `today`.
SearchReading readSearch(const QString &text, const QVector<SearchChip> &before, const SearchNames &names,
                         const QLocale &locale, const QDate &today, const QVector<SearchTurn> &turns = {});

// A search that has ended, as the grid shows it and the history keeps it.
struct SearchResult {
    SearchQuery query;
    SearchHitsPtr hits; // null: the query is a filter for a view (isViewFilter)
    bool capped = false; // only the best matches are shown
    IndexProblem problem = IndexProblem::None; // why there are none, other than that none match
    QString person; // NoPicture: of whom
    bool weak = false; // nobody searched for has a match that is more than a guess
    Library library = Library::Both; // the one searched
    QString cover{}; // a photo it found, as "source|id"; empty: none, or a view filter
    qsizetype unlocated = 0; // a description with a place: how many photos without a location match it too
    PhotoLook look{}; // the cover's, when the index was read
    QString absentPlace{}; // one the description names that no photo is in, as it is shown: "Zürich"
    bool opened = false; // from a photo or a person, and not made of the search shown: a step of history of its own
    int confirmed = -1; // how many of the first photos a check confirmed (#994): kBestDay's; -1: it looked at none
};
using SearchResultPtr = std::shared_ptr<const SearchResult>;

} // namespace chitra
