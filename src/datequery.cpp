#include "datequery.h"

#include "translator.h"

#include <QCoreApplication>
#include <QList>
#include <QPair>
#include <QDate>
#include <QRegularExpression>
#include <QStringList>

#include <algorithm>

namespace chitra {

namespace {

struct Text {
    Q_DECLARE_TR_FUNCTIONS(DateQuery)
};

// Any script's decimal digits as ASCII, so Arabic-Indic digits read like 0-9.
QString asciiDigits(QString text) {
    for (QChar &c : text) {
        if (c.isDigit() && c.unicode() > 0x7f)
            c = QChar('0' + c.digitValue());
    }
    return text;
}

QString foldName(QString name) {
    name = name.toCaseFolded();
    while (name.endsWith(QLatin1Char('.')))
        name.chop(1);
    return name;
}

// 1..12 for a month name (long, short or standalone, in the locale or English), or a
// prefix of at least three letters that only one month's long name starts with; else 0.
int monthFromName(const QString &token, const QLocale &locale) {
    const QString word = foldName(token);
    if (word.isEmpty())
        return 0;
    int prefixMonth = 0;
    bool prefixAmbiguous = false;
    for (const QLocale &l : {locale, QLocale(QLocale::English)}) {
        for (int m = 1; m <= 12; ++m) {
            for (const QString &name : {l.monthName(m, QLocale::LongFormat), l.monthName(m, QLocale::ShortFormat),
                                        l.standaloneMonthName(m, QLocale::LongFormat),
                                        l.standaloneMonthName(m, QLocale::ShortFormat)}) {
                if (foldName(name) == word)
                    return m;
            }
            if (word.size() >= 3 && foldName(l.monthName(m, QLocale::LongFormat)).startsWith(word)) {
                if (prefixMonth != 0 && prefixMonth != m)
                    prefixAmbiguous = true;
                prefixMonth = m;
            }
        }
    }
    return prefixAmbiguous ? 0 : prefixMonth;
}

// Takes a month name that has a space in it ("tháng 7" in Vietnamese) out of text, which
// is case folded, and returns its month; 0 if there is none. Longest names first, so
// "tháng 10" isn't read as "tháng 1" followed by a 0.
int takeSpacedMonthName(QString &text, const QLocale &locale) {
    QList<QPair<QString, int>> names;
    for (const QLocale &l : {locale, QLocale(QLocale::English)}) {
        for (int m = 1; m <= 12; ++m) {
            for (const QString &name : {l.monthName(m, QLocale::LongFormat), l.monthName(m, QLocale::ShortFormat),
                                        l.standaloneMonthName(m, QLocale::LongFormat),
                                        l.standaloneMonthName(m, QLocale::ShortFormat)}) {
                const QString folded = foldName(name);
                if (folded.contains(QLatin1Char(' ')))
                    names.append({folded, m});
            }
        }
    }
    std::sort(names.begin(), names.end(), [](const auto &a, const auto &b) { return a.first.size() > b.first.size(); });
    const auto boundary = [&](qsizetype i) {
        return i < 0 || i >= text.size() || text[i] == QLatin1Char(' ') || text[i] == QLatin1Char(',')
            || text[i] == QLatin1Char('.');
    };
    for (const auto &[name, m] : names) {
        for (qsizetype at = text.indexOf(name); at >= 0; at = text.indexOf(name, at + 1)) {
            if (boundary(at - 1) && boundary(at + name.size())) {
                text.replace(at, name.size(), QLatin1Char(' '));
                return m;
            }
        }
    }
    return 0;
}

DateQuery checked(int year, int month, int day) {
    DateQuery q;
    q.year = year;
    q.month = month;
    q.day = day;
    if (year < 1 || (month != 0 && (month < 1 || month > 12)) || (day != 0 && !QDate(year, month, day).isValid()))
        q.kind = DateQuery::Invalid;
    else
        q.kind = day != 0 ? DateQuery::Day : month != 0 ? DateQuery::Month : DateQuery::Year;
    return q;
}

} // namespace

int DateQuery::firstLocalDay() const {
    return year * 10000 + qMax(1, month) * 100 + qMax(1, day);
}

int DateQuery::lastLocalDay() const {
    if (kind == Day)
        return firstLocalDay();
    if (kind == Month)
        return year * 10000 + month * 100 + QDate(year, month, 1).daysInMonth();
    return year * 10000 + 1231;
}

DateQuery parseDateQuery(const QString &text, const QLocale &locale) {
    const QString input = asciiDigits(text.simplified());
    if (input.isEmpty())
        return {};

    // All numbers: year first, as ISO 8601 writes it.
    static const QRegularExpression iso(QStringLiteral("^(\\d{4})(?:-(\\d{1,2})(?:-(\\d{1,2}))?)?$"));
    if (const auto match = iso.match(input); match.hasMatch()) {
        const int month = match.captured(2).toInt();
        const int day = match.captured(3).toInt();
        if (match.hasCaptured(2) && month == 0)
            return checked(match.captured(1).toInt(), -1, 0);
        if (match.hasCaptured(3) && day == 0)
            return checked(match.captured(1).toInt(), month, -1);
        return checked(match.captured(1).toInt(), month, day);
    }

    // A month name, a four-digit year and an optional day, in any order ("14. juli 2019").
    static const QRegularExpression separators(QStringLiteral("[\\s,]+"));
    static const QRegularExpression number(QStringLiteral("^(\\d+)\\.?$"));
    QString rest = input.toCaseFolded();
    int year = 0, day = 0;
    int month = takeSpacedMonthName(rest, locale);
    for (const QString &token : rest.split(separators, Qt::SkipEmptyParts)) {
        if (const auto digits = number.match(token); digits.hasMatch()) {
            const QString n = digits.captured(1);
            int &slot = n.size() == 4 ? year : day;
            if (slot != 0 || n.size() > 4 || n.size() == 3)
                return {DateQuery::Unrecognized};
            slot = n.toInt();
            if (slot == 0)
                slot = -1; // "0" or "0000" is no day or year
        } else if (const int m = monthFromName(token, locale); m != 0 && month == 0) {
            month = m;
        } else {
            return {DateQuery::Unrecognized};
        }
    }
    if (year == 0 || month == 0)
        return {DateQuery::Unrecognized};
    return checked(year, month, day);
}

QString describeDateQuery(const DateQuery &query, const QLocale &locale) {
    switch (query.kind) {
    case DateQuery::Year:
        return locale.toString(QDate(query.year, 1, 1), QStringLiteral("yyyy"));
    case DateQuery::Month:
        return Translator::formatYearMonth(locale, QDate(query.year, query.month, 1), true); // as the grid
    case DateQuery::Day:
        return locale.toString(QDate(query.year, query.month, query.day), QLocale::LongFormat);
    case DateQuery::Invalid:
        if (query.month >= 1 && query.month <= 12 && query.year >= 1)
            return Text::tr("%1 has no day %2")
                .arg(Translator::formatYearMonth(locale, QDate(query.year, query.month, 1), true))
                .arg(qMax(0, query.day));
        if (query.year >= 1)
            return Text::tr("Months run from 1 to 12");
        return Text::tr("There is no year 0");
    case DateQuery::Empty:
    case DateQuery::Unrecognized:
        break;
    }
    return Text::tr("A year, month or day, like 2019, Jul 2019 or 14 July 2019");
}

} // namespace chitra
