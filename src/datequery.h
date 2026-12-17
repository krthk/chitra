// Go to date (Ctrl+G): reads what the user typed as a year, a month or a day.
//
// Only unambiguous forms are accepted: 2019, 2019-07, 2019-07-14, and a month name with a
// year and an optional day in any order (Jul 2019, 14 July 2019, July 14, 2019). Month names
// come from the active locale and from English; all-number forms are year first, so 07/08
// never has to be guessed.

#pragma once

#include <QLocale>
#include <QString>

namespace chitra {

struct DateQuery {
    enum Kind {
        Empty,
        Unrecognized, // not one of the forms above
        Invalid,      // the right form, but no such date (2019-13, 30 February 2019)
        Year,
        Month,
        Day,
    };
    Kind kind = Empty;
    int year = 0;
    int month = 0; // 1..12 for Month and Day
    int day = 0;   // for Day

    bool isValid() const { return kind >= Year; }
    // The first and last days of the period, as local_day numbers (yyyymmdd).
    int firstLocalDay() const;
    int lastLocalDay() const;
};

DateQuery parseDateQuery(const QString &text, const QLocale &locale);

// The date as the user should read it back ("July 2019"), or why it isn't one.
QString describeDateQuery(const DateQuery &query, const QLocale &locale);

} // namespace chitra
