// What the search field holds (#465), and how what the user typed is read: "quoted words" are
// text in photos, a date is a date, the name of someone named in iCloud Photos is that person,
// and what is left describes the picture. Pure: names and locale are passed in.

#pragma once

#include <QLocale>
#include <QString>
#include <QStringList>
#include <QVector>

#include <memory>

#include "catalogsnapshot.h"

namespace chitra {

struct SearchChip {
    enum Kind { Person, Date, Words };
    Kind kind = Person;
    QString label;     // as shown: "Anna", "June 2021", "green market"
    QString typed;     // what the user wrote for it, to turn it back into text
    QStringList names; // Person: any of these people, by their full names
    int firstDay = 0;  // Date: the days it covers, as local_day (yyyymmdd)
    int lastDay = 0;
};

struct SearchQuery {
    QVector<SearchChip> chips; // all must match
    QString text;              // describes the picture; empty: only exact parts

    bool isEmpty() const { return chips.isEmpty() && text.isEmpty(); }
    const SearchChip *date() const;
};

// Reads `text` typed after `before`'s chips, which stay; a new date replaces theirs. `plain`:
// words that were turned back into text, and stay text.
SearchQuery parseSearch(const QString &text, const QVector<SearchChip> &before, const QStringList &names,
                        const QLocale &locale, int thisYear, const QStringList &plain = {});

// Why a search has nothing to show, other than that nothing matches.
enum class SearchProblem {
    None,
    NoIndex,      // `chitra index` has not run
    OtherVersion, // the index is from another version
    NoText,       // no photo's text has been read yet
    NoFaces,      // nor looked at for faces
    NoPicture,    // no reference picture of the person here
    NoUv,         // uv isn't installed
    NoRuntime,    // uv no longer has what the worker needs
    SampleLibrary,
    Failed,
};

// A search that has ended, as the grid shows it and the history keeps it.
struct SearchResult {
    SearchQuery query;
    SearchHitsPtr hits; // null: the date alone says which photos
    bool capped = false; // only the best matches are shown
    SearchProblem problem = SearchProblem::None;
    QString person; // NoPicture: of whom
    Library library = Library::Both; // the one searched
};
using SearchResultPtr = std::shared_ptr<const SearchResult>;

} // namespace chitra
