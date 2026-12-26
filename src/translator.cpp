#include "translator.h"

#include <QCoreApplication>
#include <QDir>
#include <QFile>
#include <QFileInfo>
#include <QGuiApplication>
#include <QJsonDocument>
#include <QJsonObject>
#include <QLocale>
#include <QRegularExpression>

namespace {

bool isSharedUserRoot(const QString &path) {
    const QString clean = QDir::cleanPath(path);
    const QString home = QDir::cleanPath(QDir::homePath());
    const QString temp = QDir::cleanPath(QDir::tempPath());
    const QString runtime = qEnvironmentVariable("XDG_RUNTIME_DIR");
    return clean == "/" || clean == "/tmp" || clean == "/var/tmp" || clean == "/var"
        || clean == "/home" || clean == "/run" || clean == temp
        || (!runtime.isEmpty() && clean == QDir::cleanPath(runtime))
        || clean == home || clean == home + "/.config"
        || clean == home + "/.local" || clean == home + "/.local/state";
}

bool hasCatalog(const QString &catalogDirectory, const QString &code) {
    return !code.isEmpty() && QFileInfo::exists(catalogDirectory + "/" + code + ".json");
}

} // namespace

bool Translator::yearPrecedesMonth(const QLocale &locale) {
    if (locale.language() == QLocale::Chinese || locale.language() == QLocale::Japanese
        || locale.language() == QLocale::Korean)
        return true;
    const QString fmt = locale.dateFormat(QLocale::LongFormat);
    const qsizetype yPos = fmt.indexOf(QLatin1Char('y'));
    const qsizetype mPos = fmt.indexOf(QLatin1Char('M'));
    return yPos >= 0 && mPos >= 0 && yPos < mPos;
}

QString Translator::detectLanguageForLocale(const QLocale &sys, const QString &catalogDirectory) {
    const QString bcp47 = sys.bcp47Name().replace('_', '-');
    const QString nameTag = sys.name().replace('_', '-');
    const QString base = bcp47.section('-', 0, 0).toLower();

    // For Chinese, resolve the writing system before territory so explicit script tags
    // (zh_Hans_TW, zh_Hant_CN) match the requested script instead of the territory.
    if (sys.language() == QLocale::Chinese) {
        if (sys.script() == QLocale::TraditionalChineseScript
            || bcp47.startsWith(QLatin1String("zh-Hant"))) {
            if (hasCatalog(catalogDirectory, QStringLiteral("zh-TW")))
                return QStringLiteral("zh-TW");
        } else if (sys.script() == QLocale::SimplifiedChineseScript
                   || bcp47.startsWith(QLatin1String("zh-Hans"))) {
            if (hasCatalog(catalogDirectory, QStringLiteral("zh-CN")))
                return QStringLiteral("zh-CN");
        }
    }

    // Check language-territory first: Qt 6 strips the most populous territory from
    // bcp47Name() (pt_BR -> "pt"), which would otherwise shadow a regional catalog
    // like pt-BR.json when base pt.json also exists.
    for (const QString &candidate : {nameTag, bcp47}) {
        if (hasCatalog(catalogDirectory, candidate))
            return candidate;
    }
    if (sys.language() == QLocale::Chinese && hasCatalog(catalogDirectory, QStringLiteral("zh-CN")))
        return QStringLiteral("zh-CN");
    if ((base == QLatin1String("nb") || base == QLatin1String("nn"))
        && hasCatalog(catalogDirectory, QStringLiteral("no")))
        return QStringLiteral("no");
    if (hasCatalog(catalogDirectory, base))
        return base;
    return QStringLiteral("en");
}

QString Translator::formatYearMonth(const QLocale &locale, const QDate &date, bool full) {
    if (!date.isValid())
        return {};
    if (locale.language() == QLocale::Chinese || locale.language() == QLocale::Japanese)
        return locale.toString(date, QStringLiteral("yyyy年M月"));
    if (locale.language() == QLocale::Korean)
        return locale.toString(date, QStringLiteral("yyyy년 M월"));
    const QString monthName = locale.standaloneMonthName(date.month(),
                                                         full ? QLocale::LongFormat : QLocale::ShortFormat);
    const QString yearText = locale.toString(date, QStringLiteral("yyyy"));
    return yearPrecedesMonth(locale)
        ? QStringLiteral("%1 %2").arg(yearText, monthName)
        : QStringLiteral("%1 %2").arg(monthName, yearText);
}

QString Translator::formatYearMonthRange(const QLocale &locale, const QDate &start, const QDate &end, bool full) {
    if (!start.isValid() || !end.isValid())
        return {};
    if (start.year() == end.year() && start.month() == end.month())
        return formatYearMonth(locale, end, full);
    if (start.year() == end.year()) {
        const QLocale::FormatType fmt = full ? QLocale::LongFormat : QLocale::ShortFormat;
        if (yearPrecedesMonth(locale))
            return QStringLiteral("%1–%2").arg(formatYearMonth(locale, start, full),
                                               locale.standaloneMonthName(end.month(), fmt));
        return QStringLiteral("%1–%2").arg(locale.standaloneMonthName(start.month(), fmt),
                                           formatYearMonth(locale, end, full));
    }
    return QStringLiteral("%1–%2").arg(start.year()).arg(end.year());
}

QString Translator::formatShortDay(const QLocale &locale, const QDate &date, bool withYear) {
    if (!date.isValid())
        return {};
    // The language's long form of a day, without the weekday and with the month's short name: "Sep 12, 2025",
    // "12. Sep. 2025", "2025年9月12日"; without the year: "Sep 12", "12. Sep.", "9月12日".
    QString format = locale.dateFormat(QLocale::LongFormat);
    static const QRegularExpression weekday(QStringLiteral("[\\s,\u060c]*d{4}[\\s,\u060c]*"));
    static const QRegularExpression leading(QStringLiteral("^'[^']*'\\s*")); // Danish "'den' d. MMMM"
    format.replace(weekday, QStringLiteral(" "));
    format = format.trimmed().remove(leading).replace(QStringLiteral("MMMM"), QStringLiteral("MMM"));
    if (!withYear) {
        // The year, with what joins it: ", yyyy", " 'de' yyyy", "yyyy年", " yyyy 'г'.".
        // (Russian's " 'г'." follows the year after a narrow no-break space: a space too.)
        static const QRegularExpression year(QStringLiteral("(\\s*'[^']*')?[\\s,\u060c]*y+[\u5e74\ub144]?(\\s*'[^']*'\\.?)?\\s*"),
                                             QRegularExpression::UseUnicodePropertiesOption);
        format.replace(year, QStringLiteral(" "));
        format = format.trimmed();
    }
    return locale.toString(date, format);
}

QString Translator::formatYearMonth(const QDateTime &dateTime, bool full) const {
    return dateTime.isValid() ? formatYearMonth(QLocale(), dateTime.date(), full) : QString();
}

QString Translator::formatList(const QStringList &items) const {
    return QLocale().createSeparatedList(items);
}

Translator::Translator(const QString &languageFile, const QString &catalogDirectory, QObject *parent)
    : QTranslator(parent),
      m_languageFile(languageFile.isEmpty() ? QDir::homePath() + "/.config/omarchy/language" : languageFile),
      m_catalogDirectory(catalogDirectory) {
    m_debounce.setSingleShot(true);
    m_debounce.setInterval(80);
    // Don't restart an armed timer: continuous churn in a watched parent directory
    // must not starve reload() indefinitely (#515).
    const auto scheduleReload = [this] {
        if (!m_debounce.isActive())
            m_debounce.start();
    };
    connect(&m_watcher, &QFileSystemWatcher::directoryChanged, this, scheduleReload);
    connect(&m_watcher, &QFileSystemWatcher::fileChanged, this, scheduleReload);
    connect(&m_debounce, &QTimer::timeout, this, &Translator::reload);
    reload();
}

QString Translator::language() const {
    QReadLocker locker(&m_lock);
    return m_language;
}

bool Translator::isEmpty() const {
    QReadLocker locker(&m_lock);
    return m_strings.isEmpty();
}

// Unregistered before the catalog and its lock go, since a worker thread can
// still be translating through QCoreApplication while the app shuts down;
// one outliving the application (a test's) has nothing to unregister from.
Translator::~Translator() {
    if (QCoreApplication::instance())
        QCoreApplication::removeTranslator(this);
}

// One registry code on the first line; anything else, or no file, is English.
QString Translator::readLanguage(const QString &path) {
    QFile file(path);
    if (!file.open(QIODevice::ReadOnly))
        return "en";
    const QString code = QString::fromUtf8(file.readLine()).trimmed();
    static const QRegularExpression valid("^[a-z]{2,3}(-[A-Za-z]{2})?$");
    return valid.match(code).hasMatch() ? code : "en";
}

// CLDR cardinal plural categories for whole counts, for Omarchy's languages
// (the same rules as Omarchy's shell/Commons/Plural.js).
QString Translator::pluralCategory(const QString &language, long long count) {
    const long long n = count < 0 ? -count : count, n10 = n % 10, n100 = n % 100;
    const bool millions = n != 0 && n % 1000000 == 0;
    const bool teens = n100 >= 12 && n100 <= 14;
    const QString code = language;
    auto in = [&](std::initializer_list<const char *> codes) {
        for (const char *c : codes) if (code == QLatin1String(c)) return true;
        return false;
    };
    if (in({"ja", "ko", "zh-CN", "zh-TW", "th", "vi", "id", "ms"})) return "other";
    if (in({"hi", "bn", "fa", "si"})) return n <= 1 ? "one" : "other";
    if (in({"fr", "pt-BR"})) return n <= 1 ? "one" : millions ? "many" : "other";
    if (in({"ca", "es", "es-MX", "it", "pt"})) return n == 1 ? "one" : millions ? "many" : "other";
    if (code == "fil") return (n10 == 4 || n10 == 6 || n10 == 9) ? "other" : "one";
    if (code == "is") return n10 == 1 && n100 != 11 ? "one" : "other";
    if (in({"cs", "sk"})) return n == 1 ? "one" : n >= 2 && n <= 4 ? "few" : "other";
    if (code == "pl") return n == 1 ? "one" : n10 >= 2 && n10 <= 4 && !teens ? "few" : "many";
    if (in({"ru", "uk"})) return n10 == 1 && n100 != 11 ? "one" : n10 >= 2 && n10 <= 4 && !teens ? "few" : "many";
    if (in({"hr", "sr"})) return n10 == 1 && n100 != 11 ? "one" : n10 >= 2 && n10 <= 4 && !teens ? "few" : "other";
    if (code == "sl") return n100 == 1 ? "one" : n100 == 2 ? "two" : n100 >= 3 && n100 <= 4 ? "few" : "other";
    if (code == "lt") return n100 >= 11 && n100 <= 19 ? "other" : n10 == 1 ? "one" : n10 >= 2 ? "few" : "other";
    if (code == "lv") return n10 == 0 || (n100 >= 11 && n100 <= 19) ? "zero" : n10 == 1 ? "one" : "other";
    if (code == "ro") return n == 1 ? "one" : n == 0 || (n100 >= 1 && n100 <= 19) ? "few" : "other";
    if (code == "ar") {
        if (n <= 2) return n == 0 ? "zero" : n == 1 ? "one" : "two";
        return n100 >= 3 && n100 <= 10 ? "few" : n100 >= 11 ? "many" : "other";
    }
    if (code == "he") return n == 1 ? "one" : n == 2 ? "two" : "other";
    if (code == "ga") return n == 1 ? "one" : n == 2 ? "two" : n >= 3 && n <= 6 ? "few" : n >= 7 && n <= 10 ? "many" : "other";
    return n == 1 ? "one" : "other";
}

// The locale Omarchy formats this language with, from its registry, so the
// app's numbers and dates match the desktop's (Arabic there uses Western
// digits); without Omarchy, Qt's own locale for the code.
QLocale Translator::formatLocale(const QString &language) {
    QFile registry(qEnvironmentVariable("OMARCHY_PATH") + "/default/i18n/locales.json");
    if (registry.open(QIODevice::ReadOnly)) {
        const QString name = QJsonDocument::fromJson(registry.readAll()).object()
                                 .value(language).toObject().value("formatLocale").toString();
        if (!name.isEmpty())
            return QLocale(name);
    }
    return QLocale(language);
}

QString Translator::translate(const char *, const char *sourceText, const char *, int n) const {
    // A null string tells Qt there is no translation, so it shows the English.
    QReadLocker locker(&m_lock);
    const Entry entry = m_strings.value(QString::fromUtf8(sourceText));
    const QJsonValue &value = entry.value;
    if (value.isString())
        return value.toString();
    if (value.isObject()) {
        const QJsonObject forms = value.toObject();
        const QString form = forms.value(n < 0 ? "other" : pluralCategory(entry.language, n)).toString();
        return form.isEmpty() ? forms.value("other").toString() : form;
    }
    return {};
}

void Translator::reload() {
    const auto paths = m_watcher.files() + m_watcher.directories();
    if (!paths.isEmpty())
        m_watcher.removePaths(paths);

    // omarchy-language replaces the file, which drops it from the watch, and a
    // first pick creates it, and maybe its directory; watch the nearest
    // existing directory too unless it is a shared user root (~/.config, $HOME).
    QString directory = QFileInfo(m_languageFile).absolutePath();
    while (!QFileInfo::exists(directory) && directory != "/")
        directory = QFileInfo(directory).absolutePath();
    if (QFileInfo::exists(directory) && !isSharedUserRoot(directory))
        m_watcher.addPath(directory);
    if (QFileInfo::exists(m_languageFile))
        m_watcher.addPath(m_languageFile);

    // Catalogs are compiled in, so only a different language needs a reload.
    const bool hasLanguageFile = QFileInfo::exists(m_languageFile);
    const QString language = hasLanguageFile ? readLanguage(m_languageFile)
                                             : detectLanguageForLocale(QLocale::system(), m_catalogDirectory);
    if (language == this->language())
        return;

    // English first (it carries the plural forms of counted strings), then
    // the base language and the regional file over it (pt, then pt-BR), so a
    // missing string falls back toward English one step at a time.
    QHash<QString, Entry> strings;
    QStringList codes{"en", language.section('-', 0, 0), language};
    codes.removeDuplicates();
    for (const auto &code : codes) {
        QFile catalog(m_catalogDirectory + "/" + code + ".json");
        if (!catalog.open(QIODevice::ReadOnly))
            continue;
        const QJsonObject object = QJsonDocument::fromJson(catalog.readAll()).object();
        for (auto it = object.begin(); it != object.end(); ++it)
            if ((it.value().isString() && !it.value().toString().isEmpty()) || it.value().isObject())
                strings.insert(it.key(), {it.value(), code});
    }

    {
        QWriteLocker locker(&m_lock);
        m_language = language;
        m_strings = strings;
    }
    // Dates, numbers, and Qt's own day and month names follow the Omarchy language
    // when configured; on non-Omarchy desktops preserve the user's system locale.
    const QLocale locale = hasLanguageFile ? formatLocale(language) : QLocale::system();
    if (hasLanguageFile)
        QLocale::setDefault(locale);
    QGuiApplication::setLayoutDirection(locale.textDirection());
    emit changed();
}
