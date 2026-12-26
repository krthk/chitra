#pragma once

#include <QDate>
#include <QDateTime>
#include <QFileSystemWatcher>
#include <QHash>
#include <QJsonValue>
#include <QLocale>
#include <QReadWriteLock>
#include <QTimer>
#include <QTranslator>

// Follows the language picked under Omarchy's Setup > Region > Language. Catalogs are
// flat JSON objects from English source text to translation, one per Omarchy
// language code (i18n/da.json, i18n/pt-BR.json), so QML keeps plain
// qsTr("Save") and C++ keeps tr("Save"). A counted string,
// qsTr("%n clips", "", count), maps to an object of plural forms keyed by
// CLDR category ({"one": "%n klip", "other": "%n klip"}).
class Translator : public QTranslator {
    Q_OBJECT
    Q_PROPERTY(QString language READ language NOTIFY changed)

public:
    explicit Translator(const QString &languageFile = {}, const QString &catalogDirectory = ":/i18n",
                        QObject *parent = nullptr);
    ~Translator() override;

    QString language() const;
    bool isEmpty() const override;
    QString translate(const char *context, const char *sourceText, const char *disambiguation = nullptr,
                      int n = -1) const override;

    static QString readLanguage(const QString &path);
    static QString detectLanguageForLocale(const QLocale &locale, const QString &catalogDirectory);
    static QString pluralCategory(const QString &language, long long count);
    static QLocale formatLocale(const QString &language);
    static bool yearPrecedesMonth(const QLocale &locale);
    static QString formatYearMonth(const QLocale &locale, const QDate &date, bool full = false);
    static QString formatYearMonthRange(const QLocale &locale, const QDate &start, const QDate &end, bool full = false);
    // A day with the month's short name, as the language writes it ("Sep 12, 2025"), with or without its year.
    static QString formatShortDay(const QLocale &locale, const QDate &date, bool withYear = true);
    Q_INVOKABLE QString formatYearMonth(const QDateTime &dateTime, bool full = false) const;
    // "Anna, Ben and Cy", as the language joins them.
    Q_INVOKABLE QString formatList(const QStringList &items) const;

signals:
    void changed();

private:
    void reload();

    QString m_languageFile;
    QString m_catalogDirectory;
    // A translation, and the language whose catalog it came from, so a
    // counted string falling back to English takes English plural rules.
    struct Entry {
        QJsonValue value;
        QString language;
    };

    // translate() also runs on worker threads (an app's background errors),
    // while a language switch replaces the catalog on the GUI thread.
    mutable QReadWriteLock m_lock;
    QString m_language;
    QHash<QString, Entry> m_strings;
    QFileSystemWatcher m_watcher;
    QTimer m_debounce;
};
