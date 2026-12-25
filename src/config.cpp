#include "config.h"

#include <QDir>
#include <QFile>
#include <QFileInfo>
#include <QMutexLocker>
#include <QRandomGenerator>
#include <QSaveFile>
#include <QSet>
#include <QMap>
#include <QSettings>
#include <QStringDecoder>

#include <cerrno>
#include <cmath>
#include <cstring>
#include <optional>

#include <fcntl.h>
#include <unistd.h>

// Header-only, in this file alone: ~120 KB of binary and nothing to install, where the
// distribution's shared library would add a runtime package. Formatters aren't needed:
// saving edits the user's text rather than printing a TOML document.
#define TOML_HEADER_ONLY 1
#define TOML_ENABLE_FORMATTERS 0
#include <toml++/toml.hpp>

namespace chitra::config {

const QVector<Setting> &schema() {
    static const QVector<Setting> settings = {
        // A fixed cache limit in GB instead of Auto (Q20). Unset or 0: Auto.
        {QStringLiteral("cache.limit_gb"), Type::Number, QVariant(), 0, nullptr, true,
         "A fixed cache limit in GB instead of Auto. 0 is Auto. If the disk runs low, Chitra still uses less."},
        // Background preparation of small previews for uncached photos (Q22).
        {QStringLiteral("cache.prepare_previews"), Type::Bool, true, 0, nullptr, false,
         "Prepare small previews of photos that aren't cached yet, in the background."},
        // The switch every iCloud write sits behind (F0.6). On by default: turning it off
        // makes Chitra read-only.
        {QStringLiteral("icloud.writes"), Type::Bool, true, 0, "CHITRA_ICLOUD_WRITES", false,
         "Allow changes to iCloud: favoriting, moving a photo to Recently Deleted, and adding photos."},
        // What goes on once the window has closed (#620).
        {QStringLiteral("icloud.work_after_close"), Type::Bool, true, 0, "CHITRA_WORK_AFTER_CLOSE", true,
         "Finish a running sync, uploads and getting search ready after the window closes; after that nothing is left running. `chitra status` shows what goes on, `chitra stop` ends it."},
        // A systemd user timer (#622, Q62).
        {QStringLiteral("icloud.catch_up"), Type::Choice, QStringLiteral("off"), 0, "CHITRA_CATCH_UP", true,
         "Run `chitra sync` on a schedule, also while Chitra is closed: off, hourly or daily. It needs systemd, "
         "whose timer starts it; nothing of Chitra runs in between.",
         {QStringLiteral("off"), QStringLiteral("hourly"), QStringLiteral("daily")}},
        // Whether videos and Live Photos open without sound. The viewer's mute toggle still
        // wins for the rest of the session.
        {QStringLiteral("viewer.videos_start_muted"), Type::Bool, false, 0, "CHITRA_VIDEOS_START_MUTED", true,
         "Start videos and Live Photos muted. If you mute or unmute in the viewer, that choice lasts until you quit."},
        // What a drag-out hands to other apps (#283); videos always go out as they are.
        {QStringLiteral("drag.format"), Type::Choice, QStringLiteral("auto"), 0, "CHITRA_DRAG_FORMAT", true,
         "The file other apps get when you drag a photo out: auto (the original when browsers and chat apps "
         "accept it, else iCloud's JPEG version), jpeg (always iCloud's JPEG version, with edits) or original (always the original file, "
         "without edits). Videos always go out as they are.",
         {QStringLiteral("auto"), QStringLiteral("jpeg"), QStringLiteral("original")}},
        // The grid view Chitra opens in (#282); keys 1-4 still switch it for the session.
        {QStringLiteral("grid.default_view"), Type::Choice, QStringLiteral("days"), 0, "CHITRA_GRID_VIEW", false,
         "The grid view Chitra opens in: years, months, days or all (every photo in one dense grid). "
         "Keys 1-4 switch views afterwards without changing this.",
         {QStringLiteral("years"), QStringLiteral("months"), QStringLiteral("days"), QStringLiteral("all")}},
        // Whether the index search and People need is kept up to date without being asked (#481).
        {QStringLiteral("search.index"), Type::Choice, QStringLiteral("auto"), 0, "CHITRA_SEARCH_INDEX", true,
         "How search gets ready, on this computer: auto (by itself, while Chitra is open; it downloads the software and models "
         "for it, and photos from iCloud that aren't here), local (the same, but no photos are downloaded for it) or manual "
         "(only when you start it, in Search, in People or with `chitra index`).",
         {QStringLiteral("auto"), QStringLiteral("local"), QStringLiteral("manual")}},
        // How long each photo of a slideshow (F1.18, Shift+S) stays on screen.
        {QStringLiteral("slideshow.interval_s"), Type::Number, 5.0, 1, nullptr, true,
         "Seconds each photo stays on screen in a slideshow (Shift+S), from 1 to 600.", {}, 600},
    };
    return settings;
}

const Setting *find(const QString &id) {
    for (const Setting &s : schema())
        if (s.id == id)
            return &s;
    return nullptr;
}

bool setByEnvironment(const Setting &setting) {
    if (!setting.env)
        return false;
    const QString env = qEnvironmentVariable(setting.env).trimmed();
    if (env.isEmpty())
        return false;
    return setting.type != Type::Choice || setting.choices.contains(env.toLower());
}

namespace {

const QString kName = QStringLiteral("config.toml");
const QString kWrites = QStringLiteral("icloud.writes");

QString fromStd(std::string_view s) {
    return QString::fromUtf8(s.data(), qsizetype(s.size()));
}

// The file as toml++ reads it, or the syntax error that stops it. TOML syntax is the
// library's job; Chitra only decides what the settings in it mean.
struct Parsed {
    std::optional<toml::table> doc;
    QString error; // "config.toml line N: …" when doc is empty
};

Parsed parse(const QString &text) {
    const QByteArray utf8 = text.toUtf8();
    try {
        return {toml::parse(std::string_view(utf8.constData(), size_t(utf8.size()))), {}};
    } catch (const toml::parse_error &e) {
        return {std::nullopt, QStringLiteral("%1 line %2: %3")
                                  .arg(kName).arg(e.source().begin.line).arg(fromStd(e.description()))};
    }
}

// A TOML value as the settings compare it: integers count as numbers.
QVariant toVariant(const toml::node &node) {
    if (const auto b = node.value_exact<bool>())
        return *b;
    if (const auto i = node.value_exact<int64_t>())
        return double(*i);
    if (const auto d = node.value_exact<double>())
        return std::isfinite(*d) ? QVariant(*d) : QVariant(QStringLiteral("nan"));
    if (const auto s = node.value_exact<std::string>())
        return fromStd(*s);
    return {}; // an array, table or date
}

// value made valid for setting, or an error. Numbers below the minimum are refused rather
// than clamped, so a typo doesn't silently become a different limit.
std::optional<QVariant> validate(const Setting &setting, const QVariant &value, QString *error) {
    switch (setting.type) {
    case Type::Bool:
        if (value.typeId() == QMetaType::Bool)
            return value;
        *error = QStringLiteral("%1 must be true or false").arg(setting.id);
        return std::nullopt;
    case Type::Number:
        if (value.typeId() != QMetaType::Double) {
            *error = QStringLiteral("%1 must be a number").arg(setting.id);
            return std::nullopt;
        }
        if (value.toDouble() < setting.min) {
            *error = QStringLiteral("%1 must be at least %2").arg(setting.id).arg(setting.min);
            return std::nullopt;
        }
        if (setting.max > 0 && value.toDouble() > setting.max) {
            *error = QStringLiteral("%1 must be at most %2").arg(setting.id).arg(setting.max);
            return std::nullopt;
        }
        return value;
    case Type::Choice:
        if (value.typeId() == QMetaType::QString && setting.choices.contains(value.toString()))
            return value;
        *error = QStringLiteral("%1 must be one of %2").arg(setting.id, setting.choices.join(QStringLiteral(", ")));
        return std::nullopt;
    }
    return std::nullopt;
}

struct FileValues {
    bool readable = true; // false: a syntax error, so nothing in the file is used
    QHash<QString, QVariant> valid; // ids the file sets to a usable value
    QSet<QString> present; // ids the file sets at all, usable or not
    QStringList warnings;
};

FileValues parseFile(const QString &text) {
    FileValues out;
    const Parsed parsed = parse(text);
    if (!parsed.doc) {
        out.readable = false;
        out.warnings << parsed.error + QStringLiteral("; Chitra can't read the file until this is fixed");
        return out;
    }
    QMap<qint64, QStringList> byLine; // warnings in file order (toml++ keeps keys sorted)
    const auto warn = [&](const toml::key &key, const QString &msg) {
        byLine[qint64(key.source().begin.line)] << QStringLiteral("%1 line %2: %3").arg(kName).arg(key.source().begin.line).arg(msg);
    };
    for (auto &&[tableKey, tableNode] : *parsed.doc) {
        const QString table = fromStd(tableKey.str());
        const toml::table *t = tableNode.as_table();
        if (!t) {
            if (table == u"icloud") // [[icloud]] and the like: writes may be in there
                out.present.insert(kWrites);
            warn(tableKey, QStringLiteral("unknown setting %1, ignored").arg(table));
            continue;
        }
        for (auto &&[key, node] : *t) {
            const QString id = table + u'.' + fromStd(key.str());
            const Setting *setting = find(id);
            if (!setting) {
                warn(key, QStringLiteral("unknown setting %1, ignored").arg(id));
                continue;
            }
            out.present.insert(id);
            QString error;
            if (const auto v = validate(*setting, toVariant(node), &error))
                out.valid.insert(id, *v);
            else if (id == kWrites)
                warn(key, error + QStringLiteral("; read as false until this is fixed"));
            else
                warn(key, error + QStringLiteral("; using the default"));
        }
    }
    for (const QStringList &warnings : std::as_const(byLine))
        out.warnings << warnings;
    return out;
}

bool envBool(const QString &raw) {
    const QString v = raw.trimmed().toLower();
    return v == u"1" || v == u"true" || v == u"yes" || v == u"on";
}

QString serialize(const Setting &setting, const QVariant &value) {
    switch (setting.type) {
    case Type::Bool:
        return value.toBool() ? QStringLiteral("true") : QStringLiteral("false");
    case Type::Number: {
        const double d = value.toDouble();
        if (d == std::floor(d) && std::abs(d) < 1e15)
            return QString::number(qint64(d));
        return QString::number(d, 'g', 17);
    }
    case Type::Choice:
        return u'"' + value.toString() + u'"';
    }
    return {};
}

bool isDefault(const Setting &setting, const QVariant &value) {
    if (value.isNull())
        return true;
    return value == setting.defaultValue;
}

// Whether text, read back, gives id the value (null: the default). Every edit is checked
// this way before it is saved, so an edit that wouldn't count is never saved or trusted.
// What the file sets a setting to, before the environment. iCloud writes fail closed: a
// file Chitra can't read, or a writes line it can't use, may have meant false. Only a
// missing line means the default.
QVariant fileValue(const FileValues &file, const Setting &setting) {
    const bool unsure = setting.id == kWrites && (!file.readable || file.present.contains(setting.id));
    return file.valid.value(setting.id, unsure ? QVariant(false) : setting.defaultValue);
}

bool holds(const QString &text, const QString &id, const QVariant &value) {
    const Setting *setting = find(id);
    const FileValues file = parseFile(text);
    const QVariant want = isDefault(*setting, value) ? setting->defaultValue : value;
    return file.readable && fileValue(file, *setting) == want;
}

// Index in line of a toml++ column: 1-based, counted in code points.
qsizetype indexOf(const QString &line, toml::source_index column) {
    qsizetype i = 0;
    for (toml::source_index c = 1; c < column && i < line.size(); ++c)
        i += line.at(i).isHighSurrogate() && i + 1 < line.size() ? 2 : 1;
    return i;
}

// What settings.ini held, read the way the code before config.toml read it, so a moved
// value means what it meant there. Null when the value is the default.
QVariant fromIni(const Setting &setting, const QVariant &raw) {
    switch (setting.type) {
    case Type::Bool:
        return raw.toBool();
    case Type::Number: {
        bool ok = false;
        const double d = raw.toString().toDouble(&ok);
        return ok && d > 0 ? QVariant(d) : QVariant();
    }
    case Type::Choice:
        return {}; // never kept in settings.ini
    }
    return {};
}

bool saveText(const QString &path, const QString &text, QString *error) {
    QDir().mkpath(QFileInfo(path).absolutePath());
    QSaveFile file(path); // follows a symlinked config.toml (dotfiles) to its target
    if (!file.open(QIODevice::WriteOnly) || file.write(text.toUtf8()) < 0 || !file.commit()) {
        if (error)
            *error = QStringLiteral("Couldn't save %1: %2").arg(path, file.errorString());
        return false;
    }
    return true;
}

} // namespace

Values resolve(const QString &text) {
    const FileValues file = parseFile(text);
    Values out;
    out.warnings = file.warnings;
    out.readFailed = !file.readable;
    for (const Setting &setting : schema()) {
        QVariant value = fileValue(file, setting);
        if (setting.env && qEnvironmentVariableIsSet(setting.env)) {
            const QString env = qEnvironmentVariable(setting.env);
            if (setting.type == Type::Bool && !env.trimmed().isEmpty())
                value = envBool(env);
            else if (setting.type == Type::Choice && !env.trimmed().isEmpty()) {
                const QString choice = env.trimmed().toLower();
                if (setting.choices.contains(choice))
                    value = choice;
                else
                    out.warnings << QStringLiteral("%1 must be one of %2; ignored")
                                        .arg(QString::fromLatin1(setting.env), setting.choices.join(QStringLiteral(", ")));
            }
        }
        out.values.insert(setting.id, value);
    }
    return out;
}

QString defaultsText() {
    QString out = QStringLiteral(
        "# Chitra settings: every setting, commented out at its default.\n"
        "# Uncomment a line to change that setting. Lines left commented follow Chitra's\n"
        "# defaults, including any it changes in a later version.\n"
        "# An environment variable, where a setting has one, wins over this file.\n");
    QString table;
    for (const Setting &setting : schema()) {
        const qsizetype dot = setting.id.indexOf(u'.');
        if (const QString t = setting.id.left(dot); t != table) {
            table = t;
            out += QStringLiteral("\n[%1]\n").arg(table);
        }
        out += u'\n';
        if (setting.help)
            out += QStringLiteral("# %1\n").arg(QString::fromUtf8(setting.help));
        if (setting.env)
            out += QStringLiteral("# Environment variable: %1\n").arg(QString::fromLatin1(setting.env));
        // Without a default (Auto) the line shows the value that means the same.
        const QVariant shown = setting.defaultValue.isNull() ? QVariant(setting.min) : setting.defaultValue;
        out += QStringLiteral("#%1 = %2\n").arg(setting.id.mid(dot + 1), serialize(setting, shown));
    }
    return out;
}

QString withValue(const QString &text, const QString &id, const QVariant &value) {
    const Setting *setting = find(id);
    const Parsed parsed = parse(text);
    if (!setting || !parsed.doc)
        return text; // a file Chitra can't read is never edited
    const bool remove = isDefault(*setting, value);
    const qsizetype dot = id.indexOf(u'.');
    const QString table = id.left(dot), key = id.mid(dot + 1);
    const std::string tableName = table.toStdString(), keyName = key.toStdString();
    QStringList lines = text.split(u'\n');

    const toml::node *tableNode = parsed.doc->get(tableName);
    if (!tableNode) {
        if (remove)
            return text;
        QString out = text;
        if (!out.isEmpty() && !out.endsWith(u'\n'))
            out += u'\n';
        if (!out.trimmed().isEmpty())
            out += u'\n';
        return out + u'[' + table + QStringLiteral("]\n") + key + QStringLiteral(" = ")
            + serialize(*setting, value) + u'\n';
    }
    const toml::table *t = tableNode->as_table();
    if (!t || t->is_inline())
        return text; // cache = … already: a line or [cache] of ours would redefine it

    // Set already: replace its value, or remove its line(s) for the default.
    if (const auto it = t->find(keyName); it != t->end()) {
        const toml::source_region where = it->second.source();
        const qsizetype first = qsizetype(it->first.source().begin.line) - 1;
        const qsizetype begin = qsizetype(where.begin.line) - 1, end = qsizetype(where.end.line) - 1;
        if (remove) {
            lines.remove(first, end - first + 1);
        } else {
            const QString tail = lines.at(end).mid(indexOf(lines.at(end), where.end.column));
            lines[begin] = lines.at(begin).left(indexOf(lines.at(begin), where.begin.column))
                + serialize(*setting, value) + tail;
            lines.remove(begin + 1, end - begin);
        }
        return lines.join(u'\n');
    }
    if (remove)
        return text;

    // Not set: a line after the table's last setting, written the way those are (a header
    // table, or dotted keys such as cache.prepare_previews = false).
    qsizetype after = -1;
    for (auto &&[k, node] : *t)
        if (!node.is_table() || node.as_table()->is_inline())
            after = qMax(after, qsizetype(node.source().end.line));
    const qsizetype headerLine = qsizetype(t->source().begin.line) - 1;
    const bool header = lines.value(headerLine).trimmed().startsWith(u'[');
    if (header)
        after = qMax(after, headerLine + 1);
    if (after < 0)
        return text;
    lines.insert(after, (header ? key : id) + QStringLiteral(" = ") + serialize(*setting, value));
    return lines.join(u'\n');
}

QString readText(const QString &path, QString *error) {
    QFile file(path);
    if (!file.exists()) {
        // Missing for good, or only out of reach behind a folder that can't be entered
        // (any of them, up to the first that exists): the latter is a read failure, never
        // "no settings". (A link to nothing fails to open below.)
        QFileInfo dir(QFileInfo(path).absolutePath());
        while (!dir.exists() && dir.absolutePath() != dir.absoluteFilePath())
            dir = QFileInfo(dir.absolutePath());
        if (error && dir.exists() && !dir.isExecutable())
            *error = QStringLiteral("Couldn't read %1: a folder on its path can't be opened").arg(path);
        return {};
    }
    if (!file.open(QIODevice::ReadOnly)) {
        if (error)
            *error = QStringLiteral("Couldn't read %1: %2").arg(path, file.errorString());
        return {};
    }
    const QByteArray bytes = file.readAll();
    if (file.error() != QFileDevice::NoError) { // a partial read must never be saved over the file
        if (error)
            *error = QStringLiteral("Couldn't read %1: %2").arg(path, file.errorString());
        return {};
    }
    // Text that isn't UTF-8 would come back with replacement characters, and a save would
    // write those over what the user had. Stateless: a sequence cut off at the end of the
    // file is an error too, rather than bytes quietly left out.
    QStringDecoder utf8(QStringDecoder::Utf8, QStringDecoder::Flag::Stateless);
    QString text = utf8(bytes);
    if (utf8.hasError()) {
        if (error)
            *error = QStringLiteral("Couldn't read %1: it isn't UTF-8 text").arg(path);
        return {};
    }
    return text;
}

Created createFile(const QString &path, const QByteArray &bytes, QString *error) {
    const auto fail = [&](const QString &why) {
        if (error)
            *error = QStringLiteral("Couldn't create %1: %2").arg(path, why);
        return Created::Failed;
    };
    // Through symlinks to where the file goes, as QSaveFile does for a save.
    QFileInfo target(path);
    for (int depth = 0; depth < 128 && target.isSymLink(); ++depth)
        target.setFile(target.symLinkTarget());
    if (target.isSymLink())
        return fail(QStringLiteral("too many symbolic links"));
    if (target.exists())
        return Created::Existed;
    const QString dir = target.absolutePath();
    if (!QDir().mkpath(dir))
        return fail(QStringLiteral("its folder can't be made"));
    // Written beside it first, then linked into place: the file appears whole, and link()
    // fails rather than replace one that appeared meanwhile. Mode 0666 less the umask, as
    // QSaveFile gives a new file.
    const QByteArray tmp = QFile::encodeName(QStringLiteral("%1/.%2.%3.new").arg(
        dir, target.fileName(), QString::number(QRandomGenerator::global()->generate64(), 36)));
    const int fd = ::open(tmp.constData(), O_WRONLY | O_CREAT | O_EXCL | O_CLOEXEC, 0666);
    if (fd < 0)
        return fail(QString::fromLocal8Bit(std::strerror(errno)));
    qsizetype written = 0;
    while (written < bytes.size()) {
        const ssize_t n = ::write(fd, bytes.constData() + written, size_t(bytes.size() - written));
        if (n < 0 && errno == EINTR)
            continue;
        if (n <= 0)
            break;
        written += n;
    }
    const bool whole = written == bytes.size() && ::fsync(fd) == 0;
    const int writeErrno = errno;
    ::close(fd);
    if (!whole) {
        ::unlink(tmp.constData());
        return fail(QString::fromLocal8Bit(std::strerror(writeErrno)));
    }
    const int linked = ::link(tmp.constData(), QFile::encodeName(target.absoluteFilePath()).constData());
    const int linkErrno = errno;
    ::unlink(tmp.constData());
    if (linked == 0)
        return Created::New;
    if (linkErrno == EEXIST)
        return Created::Existed;
    return fail(QString::fromLocal8Bit(std::strerror(linkErrno)));
}

Values load(const QString &path, const QString &iniPath) {
    QString readError;
    const QString original = readText(path, &readError);
    const FileValues file = parseFile(original);
    // A file that exists but can't be read, or has a syntax error, is never written over.
    const bool canSave = readError.isEmpty() && file.readable;
    QString text = original;
    QStringList moved; // settings.ini keys config.toml now decides
    QHash<QString, QVariant> fromOld; // what settings.ini holds that config.toml doesn't set
    QStringList log, warnings;
    if (!readError.isEmpty())
        warnings << readError;
    bool movedOk = false;
    if (!iniPath.isEmpty() && QFileInfo::exists(iniPath)) {
        QSettings ini(iniPath, QSettings::IniFormat);
        for (const Setting &setting : schema()) {
            const QString key = QString(setting.id).replace(u'.', u'/');
            if (!ini.contains(key))
                continue;
            moved << key;
            // A line the user wrote for it decides, even one with a mistake in it.
            if (file.present.contains(setting.id))
                continue;
            const QVariant value = fromIni(setting, ini.value(key));
            fromOld.insert(setting.id, value);
            if (canSave)
                text = withValue(text, setting.id, value);
        }
        // Not when the file can't be read or has a syntax error: that is reported already.
        if (canSave && !moved.isEmpty()) {
            bool safe = true;
            for (auto it = fromOld.cbegin(); it != fromOld.cend(); ++it)
                safe = safe && holds(text, it.key(), it.value());
            QString saveError;
            if (!safe)
                warnings << QStringLiteral("Couldn't add settings from settings.ini to %1 safely; "
                                           "settings.ini keeps them for now").arg(kName);
            else if (text == original || saveText(path, text, &saveError))
                movedOk = true;
            else
                warnings << saveError + QStringLiteral("; settings.ini keeps its settings for now");
        }
        if (movedOk) {
            for (const QString &key : std::as_const(moved))
                ini.remove(key);
            ini.sync();
            // config.toml decides now either way; the old keys are removed again next time.
            if (ini.status() != QSettings::NoError)
                warnings << QStringLiteral("Couldn't remove the settings moved to %1 from settings.ini; "
                                           "Chitra tries again at the next start").arg(kName);
            else
                log << QStringLiteral("Moved settings from settings.ini to %1: %2")
                           .arg(kName, moved.join(QStringLiteral(", ")).replace(u'/', u'.'));
        }
    }
    Values out = resolve(movedOk ? text : original);
    // Not moved yet, though config.toml was read: settings.ini's values still apply, so a
    // fixed cache limit doesn't turn into Auto (and evict) over a permission problem. A
    // file that can't be read decides nothing, and neither does settings.ini meanwhile: it
    // could say what config.toml since changed (writes = true turned off), so the defaults
    // apply and the old keys wait. The environment still wins.
    if (!movedOk && canSave) {
        for (auto it = fromOld.cbegin(); it != fromOld.cend(); ++it) {
            const Setting *setting = find(it.key());
            if (!setByEnvironment(*setting))
                out.values.insert(it.key(), isDefault(*setting, it.value()) ? setting->defaultValue : it.value());
        }
    }
    if (!readError.isEmpty() && !setByEnvironment(*find(kWrites)))
        out.values.insert(kWrites, false); // writes fail closed, as in fileValue()
    out.readFailed = !canSave;
    out.log = log;
    out.warnings = warnings + out.warnings;
    return out;
}

void Writer::set(const QString &id, const QVariant &value) {
    QMutexLocker lock(&m_pendingMutex);
    m_pending.insert(id, value);
}

bool Writer::hasPending() {
    QMutexLocker lock(&m_pendingMutex);
    return m_saving || !m_pending.isEmpty();
}

bool Writer::flush(QString *error) {
    QMutexLocker fileLock(&m_fileMutex);
    return flushLocked(error);
}

Values Writer::reload() {
    // Under the same lock as saves: a read never sees the file halfway through a save or
    // before a change the app has already made, and the settings.ini move never races one.
    QMutexLocker fileLock(&m_fileMutex);
    QString error;
    flushLocked(&error);
    Values out = load(m_path, m_iniPath);
    // A choice made in the app that couldn't be saved yet still stands.
    QMutexLocker lock(&m_pendingMutex);
    for (auto it = m_pending.cbegin(); it != m_pending.cend(); ++it) {
        const Setting *setting = find(it.key());
        if (!setByEnvironment(*setting))
            out.values.insert(it.key(), isDefault(*setting, it.value()) ? setting->defaultValue : it.value());
    }
    return out;
}

Created Writer::createDefaults(QString *error) {
    QMutexLocker fileLock(&m_fileMutex);
    // One sequence: the file if missing, then what is pending saved into it, so the editor's
    // copy has a change made in the app just now. A value that can't be saved (a file with
    // a mistake) stays pending for the save that queued it to retry and report; the file
    // still opens, to be fixed.
    const Created created = createFile(m_path, defaultsText().toUtf8(), error);
    if (created != Created::Failed)
        flushLocked(nullptr);
    return created;
}

bool Writer::flushLocked(QString *error) {
    QHash<QString, QVariant> pending;
    {
        QMutexLocker lock(&m_pendingMutex);
        pending.swap(m_pending);
        m_saving = !pending.isEmpty();
    }
    if (pending.isEmpty())
        return true;
    QString readError;
    const QString before = readText(m_path, &readError);
    QString text = before;
    bool safe = true;
    for (auto it = pending.cbegin(); it != pending.cend(); ++it) {
        text = withValue(text, it.key(), it.value());
        safe = safe && holds(text, it.key(), it.value());
    }
    if (readError.isEmpty() && safe && (text == before || saveText(m_path, text, error))) {
        // The choice is in config.toml now: an old settings.ini key for it, left by a move
        // that couldn't finish, must not bring the old value back.
        bool retired = true;
        if (!m_iniPath.isEmpty() && QFileInfo::exists(m_iniPath)) {
            QSettings ini(m_iniPath, QSettings::IniFormat);
            for (auto it = pending.cbegin(); it != pending.cend(); ++it)
                ini.remove(QString(it.key()).replace(u'.', u'/'));
            ini.sync();
            retired = ini.status() == QSettings::NoError;
        }
        if (retired) {
            QMutexLocker lock(&m_pendingMutex);
            m_saving = false;
            return true;
        }
        if (error)
            *error = QStringLiteral("Couldn't save the setting: settings.ini can't be changed");
    } else if (error && !readError.isEmpty()) {
        *error = readError;
    } else if (error && !safe) {
        *error = QStringLiteral("Couldn't save the setting: Chitra can't safely edit %1 "
                                "(is there a mistake in it?)").arg(kName);
    }
    // Kept for the next save, unless a newer value for the same setting came meanwhile.
    QMutexLocker lock(&m_pendingMutex);
    for (auto it = pending.cbegin(); it != pending.cend(); ++it)
        if (!m_pending.contains(it.key()))
            m_pending.insert(it.key(), it.value());
    m_saving = false;
    return false;
}

} // namespace chitra::config
