#include "config.h"

#include <QDir>
#include <QFile>
#include <QFileInfo>
#include <QMutexLocker>
#include <QRegularExpression>
#include <QSaveFile>
#include <QSet>
#include <QSettings>
#include <QStringDecoder>

#include <cmath>
#include <optional>

namespace chitra::config {

const QVector<Setting> &schema() {
    static const QVector<Setting> settings = {
        // A fixed cache limit in GB instead of Auto (Q20). Unset or 0: Auto.
        {QStringLiteral("cache.limit_gb"), Type::Number, QVariant(), 0, nullptr},
        // Background preparation of small previews for uncached photos (Q22).
        {QStringLiteral("cache.prepare_previews"), Type::Bool, true, 0, nullptr},
        // The switch every iCloud write sits behind (F0.6). Off by default.
        {QStringLiteral("icloud.writes"), Type::Bool, false, 0, "CHITRA_ICLOUD_WRITES"},
    };
    return settings;
}

const Setting *find(const QString &id) {
    for (const Setting &s : schema())
        if (s.id == id)
            return &s;
    return nullptr;
}

namespace {

const QString kName = QStringLiteral("config.toml");

// One line of the file, as far as the settings are concerned.
struct Line {
    enum Kind { Blank, Table, Value, Bad } kind = Blank;
    QString table; // Table: its name. Value: the table it sits in.
    QString id; // Value: table + key
    qsizetype valueStart = -1, valueEnd = -1; // Value: where the value is in the line
    QVariant value; // Value: null when it couldn't be read (error says why)
    QString error;
    // A value that goes on past this line (a multi-line string or array). The lines up to
    // its end are part of it, not settings; unterminated: the file ends first.
    bool continues = false;
    bool unterminated = false;
    bool unknownTable = false; // a [table] header Chitra can't read; its keys are skipped
    bool continuation = false; // inside the value an earlier line started
};

// A key: bare words, or quoted ones ("writes" means writes), joined by dots.
const QString kSegment = QStringLiteral(R"((?:[A-Za-z0-9_-]+|"(?:[^"\\]|\\.)*"|'[^']*'))");
const QString kKey = QStringLiteral(R"(%1(?:\s*\.\s*%1)*)").arg(kSegment);

bool restIsComment(const QString &line, qsizetype pos) {
    while (pos < line.size() && (line.at(pos) == u' ' || line.at(pos) == u'\t' || line.at(pos) == u'\r'))
        ++pos;
    return pos == line.size() || line.at(pos) == u'#';
}

// A TOML basic string from line[pos] (the opening quote); end is just past the closing one.
std::optional<QString> basicString(const QString &line, qsizetype pos, qsizetype *end) {
    QString out;
    for (qsizetype i = pos + 1; i < line.size(); ++i) {
        const QChar c = line.at(i);
        if (c == u'"') {
            *end = i + 1;
            return out;
        }
        if (c != u'\\') {
            out += c;
            continue;
        }
        if (++i >= line.size())
            return std::nullopt;
        switch (line.at(i).unicode()) {
        case 'b': out += u'\b'; break;
        case 't': out += u'\t'; break;
        case 'n': out += u'\n'; break;
        case 'f': out += u'\f'; break;
        case 'r': out += u'\r'; break;
        case 'e': out += QChar(0x1b); break;
        case '"': out += u'"'; break;
        case '\\': out += u'\\'; break;
        case 'u':
        case 'U': {
            const int digits = line.at(i) == u'u' ? 4 : 8;
            bool ok = false;
            const uint code = line.mid(i + 1, digits).toUInt(&ok, 16);
            if (!ok || line.mid(i + 1, digits).size() != digits)
                return std::nullopt;
            const char32_t ch = code;
            out += QString::fromUcs4(&ch, 1);
            i += digits;
            break;
        }
        default:
            return std::nullopt;
        }
    }
    return std::nullopt;
}

// The dotted name a key stands for, with quoted parts decoded ("\u0077rites" is writes).
// A quoted part that is empty or has a dot in it, or an invalid escape, names something no
// setting is called, so it keeps its quotes and stays unknown.
QString normalizeKey(const QString &key) {
    static const QRegularExpression segment(kSegment);
    QStringList parts;
    for (auto it = segment.globalMatch(key); it.hasNext();) {
        const QString part = it.next().captured(0);
        std::optional<QString> name = part;
        if (part.startsWith(u'"')) {
            qsizetype end = 0;
            name = basicString(part, 0, &end);
        } else if (part.startsWith(u'\'')) {
            name = part.mid(1, part.size() - 2);
        }
        // An empty quoted name ("") must not read as no table at all.
        parts << (name && !name->isEmpty() && !(part != *name && name->contains(u'.')) ? *name : part);
    }
    return parts.join(u'.');
}

// Follows a TOML value Chitra doesn't read (an array or a multi-line string) across
// lines: its strings, escapes, comments and nested brackets, until it ends.
// TOML lets a multi-line string end in one or two quotes of its own: """a"""" is a".
qsizetype extraQuotes(const QString &line, qsizetype pos, QChar quote) {
    qsizetype n = 0;
    while (n < 2 && pos + n < line.size() && line.at(pos + n) == quote)
        ++n;
    return n;
}

struct Span {
    enum In { Code, Basic, Literal, MultiBasic, MultiLiteral } in = Code;
    int depth = 0;
    // Feeds line from pos; true once the value has ended.
    bool feed(const QString &line, qsizetype pos) {
        for (qsizetype i = pos; i < line.size(); ++i) {
            const QStringView at = QStringView(line).mid(i);
            switch (in) {
            case Basic:
            case MultiBasic:
                if (at.startsWith(u'\\'))
                    ++i;
                else if (in == MultiBasic ? at.startsWith(u"\"\"\"") : at.startsWith(u'"')) {
                    i += in == MultiBasic ? 2 + extraQuotes(line, i + 3, u'"') : 0;
                    in = Code;
                    if (depth == 0)
                        return true;
                }
                break;
            case Literal:
            case MultiLiteral:
                if (in == MultiLiteral ? at.startsWith(u"'''") : at.startsWith(u'\'')) {
                    i += in == MultiLiteral ? 2 + extraQuotes(line, i + 3, u'\'') : 0;
                    in = Code;
                    if (depth == 0)
                        return true;
                }
                break;
            case Code:
                if (at.startsWith(u'#'))
                    return false; // a comment runs to the end of the line
                if (at.startsWith(u"\"\"\"")) {
                    in = MultiBasic;
                    i += 2;
                } else if (at.startsWith(u"'''")) {
                    in = MultiLiteral;
                    i += 2;
                } else if (at.startsWith(u'"')) {
                    in = Basic;
                } else if (at.startsWith(u'\'')) {
                    in = Literal;
                } else if (at.startsWith(u'[') || at.startsWith(u'{')) {
                    ++depth;
                } else if ((at.startsWith(u']') || at.startsWith(u'}')) && --depth <= 0) {
                    return true;
                }
                break;
            }
        }
        if (in == Basic || in == Literal)
            in = Code; // single-line strings end with their line
        return false;
    }
};

// The value starting at line[pos]: a boolean, number or single-line string.
void readValue(const QString &line, qsizetype pos, Line *out, Span *span) {
    out->valueStart = pos;
    const QStringView rest = QStringView(line).mid(pos);
    qsizetype end = -1;
    if (rest.startsWith(u"\"\"\"") || rest.startsWith(u"'''")) {
        *span = Span();
        out->continues = !span->feed(line, pos);
        out->error = QStringLiteral("multi-line strings aren't supported here");
        return;
    }
    if (rest.startsWith(u'"')) {
        const auto s = basicString(line, pos, &end);
        if (!s) {
            out->error = QStringLiteral("the string isn't closed or has an unknown escape");
            return;
        }
        out->value = *s;
    } else if (rest.startsWith(u'\'')) {
        const qsizetype close = line.indexOf(u'\'', pos + 1);
        if (close < 0) {
            out->error = QStringLiteral("the string isn't closed");
            return;
        }
        out->value = line.mid(pos + 1, close - pos - 1);
        end = close + 1;
    } else if (rest.startsWith(u'[') || rest.startsWith(u'{')) {
        *span = Span();
        out->continues = !span->feed(line, pos);
        out->error = QStringLiteral("arrays and inline tables aren't supported here");
        return;
    } else {
        static const QRegularExpression token(QStringLiteral(R"(^[^\s#]+)"));
        const QString word = token.match(rest.toString()).captured(0); // matchView needs Qt 6.5
        end = pos + word.size();
        // TOML's grammar: an underscore sits between two digits, and no leading zeros.
        static const QRegularExpression number(
            QStringLiteral(R"(^[+-]?(0|[1-9]\d*(_\d+)*)(\.\d+(_\d+)*)?([eE][+-]?\d+(_\d+)*)?$)"));
        if (word == u"true" || word == u"false") {
            out->value = word == u"true";
        } else if (number.match(word).hasMatch()) {
            bool ok = false;
            const double d = QString(word).remove(u'_').toDouble(&ok);
            if (!ok || !std::isfinite(d)) {
                out->error = QStringLiteral("%1 isn't a number Chitra can use").arg(word);
                return;
            }
            out->value = d;
        } else {
            out->error = word.isEmpty() ? QStringLiteral("the value is missing")
                                        : QStringLiteral("%1 isn't a value Chitra understands").arg(word);
            return;
        }
    }
    if (!restIsComment(line, end)) {
        out->value = QVariant();
        out->error = QStringLiteral("unexpected text after the value");
        return; // saving over it replaces the rest of the line too
    }
    out->valueEnd = end;
}

Line scanLine(const QString &line, const QString &table, Span *span) {
    Line out;
    out.table = table;
    const QString trimmed = line.trimmed();
    if (trimmed.isEmpty() || trimmed.startsWith(u'#'))
        return out;
    static const QRegularExpression header(QStringLiteral(R"(^\s*\[\s*(%1)\s*\]\s*(#.*)?$)").arg(kKey));
    static const QRegularExpression keyValue(QStringLiteral(R"(^\s*(%1)\s*=\s*)").arg(kKey));
    if (const auto m = header.match(line); m.hasMatch()) {
        out.kind = Line::Table;
        out.table = normalizeKey(m.captured(1));
        return out;
    }
    if (trimmed.startsWith(u'[')) {
        out.kind = Line::Bad;
        out.unknownTable = true;
        out.error = trimmed.startsWith(QStringLiteral("[["))
            ? QStringLiteral("arrays of tables aren't supported here")
            : QStringLiteral("not a table header Chitra can read");
        return out;
    }
    if (const auto m = keyValue.match(line); m.hasMatch()) {
        out.kind = Line::Value;
        const QString key = normalizeKey(m.captured(1));
        out.id = table.isEmpty() ? key : table + u'.' + key;
        readValue(line, m.capturedEnd(0), &out, span);
        return out;
    }
    out.kind = Line::Bad;
    out.error = QStringLiteral("not a setting (expected key = value or [table])");
    return out;
}

// Each line of text with its scan, tracking the table it sits in. Lines inside a value
// that spans lines, or under a table header Chitra can't read, are never settings: they
// come back blank, since the line that started them is already reported.
QVector<Line> scan(const QStringList &lines) {
    QVector<Line> out;
    out.reserve(lines.size());
    QString table;
    bool skipping = false;
    Span span;
    qsizetype open = -1; // the line whose value is still going on
    for (const QString &text : lines) {
        if (open >= 0) {
            if (span.feed(text, 0))
                open = -1;
            Line inside;
            inside.continuation = true;
            out.push_back(inside);
            continue;
        }
        Line line = scanLine(text, table, &span);
        if (line.continues)
            open = out.size();
        if (line.kind == Line::Table) {
            table = line.table;
            skipping = false;
        } else if (line.unknownTable) {
            skipping = true;
        } else if (skipping && line.kind != Line::Blank) {
            line = Line(); // under a table Chitra can't read, already reported
        }
        out.push_back(line);
    }
    if (open >= 0)
        out[open].unterminated = true;
    return out;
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
        return value;
    }
    return std::nullopt;
}

struct FileValues {
    QHash<QString, QVariant> valid; // ids the file sets to a usable value
    QSet<QString> present; // ids the file mentions at all, usable or not
    QStringList warnings;
};

FileValues parseFile(const QString &text) {
    FileValues out;
    const QVector<Line> lines = scan(text.split(u'\n'));
    for (qsizetype i = 0; i < lines.size(); ++i) {
        const Line &line = lines.at(i);
        const auto warn = [&](const QString &msg) {
            out.warnings << QStringLiteral("%1 line %2: %3").arg(kName).arg(i + 1).arg(msg);
        };
        if (line.kind == Line::Bad) {
            warn(line.error);
            continue;
        }
        if (line.kind != Line::Value)
            continue;
        const Setting *setting = find(line.id);
        if (!setting) {
            warn(QStringLiteral("unknown setting %1, ignored").arg(line.id));
            continue;
        }
        if (out.present.contains(line.id)) {
            warn(QStringLiteral("%1 is set twice; the first one counts").arg(line.id));
            continue;
        }
        out.present.insert(line.id);
        if (!line.error.isEmpty()) {
            warn(QStringLiteral("%1: %2; using the default").arg(line.id, line.error));
            continue;
        }
        QString error;
        if (const auto v = validate(*setting, line.value, &error))
            out.valid.insert(line.id, *v);
        else
            warn(error + QStringLiteral("; using the default"));
    }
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
    }
    return {};
}

bool isDefault(const Setting &setting, const QVariant &value) {
    if (value.isNull())
        return true;
    return value == setting.defaultValue;
}

// Whether text, as Chitra reads it, gives id the value (null: the default). Every edit is
// checked this way before it is saved, so an edit that landed somewhere it doesn't count
// (inside an unfinished value, say) is never saved or trusted.
bool holds(const QString &text, const QString &id, const QVariant &value) {
    const Setting *setting = find(id);
    const FileValues file = parseFile(text);
    const QVariant want = isDefault(*setting, value) ? setting->defaultValue : value;
    return file.valid.value(id, setting->defaultValue) == want;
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
    for (const Setting &setting : schema()) {
        QVariant value = file.valid.value(setting.id, setting.defaultValue);
        if (setting.env && qEnvironmentVariableIsSet(setting.env)) {
            const QString env = qEnvironmentVariable(setting.env);
            if (setting.type == Type::Bool && !env.trimmed().isEmpty())
                value = envBool(env);
        }
        out.values.insert(setting.id, value);
    }
    return out;
}

QString withValue(const QString &text, const QString &id, const QVariant &value) {
    const Setting *setting = find(id);
    if (!setting)
        return text;
    const bool remove = isDefault(*setting, value);
    QStringList lines = text.split(u'\n');
    const QVector<Line> scanned = scan(lines);

    // The first line that sets id takes the value; any later ones (TOML forbids them, and
    // they'd count once the first is gone) are removed, each with the lines its value spans.
    QVector<qsizetype> matches;
    for (qsizetype i = 0; i < scanned.size(); ++i)
        if (scanned.at(i).kind == Line::Value && scanned.at(i).id == id)
            matches.push_back(i);
    for (const qsizetype i : std::as_const(matches))
        if (scanned.at(i).unterminated)
            return text; // its value runs to the end of the file: nothing safe to change
    for (qsizetype m = matches.size() - 1; m >= 0; --m) {
        const qsizetype i = matches.at(m);
        qsizetype end = i + 1;
        while (end < scanned.size() && scanned.at(end).continuation)
            ++end;
        const Line &line = scanned.at(i);
        if (m > 0 || remove) {
            lines.remove(i, end - i);
        } else {
            lines.remove(i + 1, end - i - 1);
            if (line.valueEnd >= 0)
                lines[i].replace(line.valueStart, line.valueEnd - line.valueStart, serialize(*setting, value));
            else // the value there couldn't be read; replace it and whatever followed it
                lines[i] = lines[i].left(line.valueStart) + serialize(*setting, value);
        }
    }
    if (!matches.isEmpty())
        return lines.join(u'\n');
    if (remove)
        return text;

    const qsizetype dot = id.indexOf(u'.');
    const QString table = id.left(dot), key = id.mid(dot + 1);
    const QString entry = key + QStringLiteral(" = ") + serialize(*setting, value);
    // After the last setting in the table, or straight under its header.
    qsizetype insertAt = -1;
    for (qsizetype i = 0; i < scanned.size(); ++i) {
        const Line &line = scanned.at(i);
        if (line.kind == Line::Table && line.table == table)
            insertAt = i + 1;
        else if (insertAt >= 0 && line.kind == Line::Value && line.table == table)
            insertAt = i + 1;
        else if (insertAt == i && line.continuation) // not inside that setting's value
            insertAt = i + 1;
        else if (insertAt >= 0 && line.kind == Line::Table)
            break;
    }
    if (insertAt >= 0) {
        lines.insert(insertAt, entry);
        return lines.join(u'\n');
    }
    // No [table], but dotted keys for it before any table: add another dotted key there,
    // since TOML forbids a [table] header for a table dotted keys already made.
    for (qsizetype i = 0; i < scanned.size() && scanned.at(i).kind != Line::Table; ++i)
        if ((scanned.at(i).kind == Line::Value && scanned.at(i).id.startsWith(table + u'.'))
            || (insertAt == i && scanned.at(i).continuation))
            insertAt = i + 1;
    if (insertAt >= 0) {
        lines.insert(insertAt, id + QStringLiteral(" = ") + serialize(*setting, value));
        return lines.join(u'\n');
    }
    // A value already named like the table (cache = { … }): a [table] would redefine it.
    for (qsizetype i = 0; i < scanned.size() && scanned.at(i).kind != Line::Table; ++i)
        if (scanned.at(i).kind == Line::Value && scanned.at(i).id == table)
            return text;
    QString out = text;
    if (!out.isEmpty() && !out.endsWith(u'\n'))
        out += u'\n';
    if (!out.trimmed().isEmpty())
        out += u'\n';
    return out + u'[' + table + QStringLiteral("]\n") + entry + u'\n';
}

QString readText(const QString &path, QString *error) {
    QFile file(path);
    if (!file.exists()) {
        // Missing for good, or only out of reach in a folder it can't enter: the latter is
        // a read failure, never "no settings". (A link to nothing fails to open below.)
        const QFileInfo dir(QFileInfo(path).absolutePath());
        if (error && dir.exists() && !dir.isExecutable())
            *error = QStringLiteral("Couldn't read %1: its folder can't be opened").arg(path);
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
    // write those over what the user had.
    QStringDecoder utf8(QStringDecoder::Utf8);
    QString text = utf8(bytes);
    if (utf8.hasError()) {
        if (error)
            *error = QStringLiteral("Couldn't read %1: it isn't UTF-8 text").arg(path);
        return {};
    }
    return text;
}

Values load(const QString &path, const QString &iniPath) {
    QString readError;
    const QString original = readText(path, &readError);
    // A file that exists but can't be read is never written over.
    const bool canSave = readError.isEmpty();
    QString text = original;
    QStringList moved; // settings.ini keys config.toml now decides
    QHash<QString, QVariant> fromOld; // what settings.ini holds that config.toml doesn't set
    QStringList log, warnings;
    if (!canSave)
        warnings << readError + QStringLiteral("; using the defaults");
    bool movedOk = false;
    if (!iniPath.isEmpty() && QFileInfo::exists(iniPath)) {
        QSettings ini(iniPath, QSettings::IniFormat);
        const FileValues file = parseFile(text);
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
            text = withValue(text, setting.id, value);
        }
        bool safe = true;
        for (auto it = fromOld.cbegin(); it != fromOld.cend(); ++it)
            safe = safe && holds(text, it.key(), it.value());
        QString saveError;
        if (!safe)
            warnings << QStringLiteral("Couldn't add settings from settings.ini to %1 safely (is a value "
                                       "there unfinished?); settings.ini keeps them for now").arg(kName);
        else if (!moved.isEmpty() && canSave && (text == original || saveText(path, text, &saveError)))
            movedOk = true;
        else if (!saveError.isEmpty())
            warnings << saveError + QStringLiteral("; settings.ini keeps its settings for now");
        if (movedOk) {
            for (const QString &key : std::as_const(moved))
                ini.remove(key);
            ini.sync();
            log << QStringLiteral("Moved settings from settings.ini to %1: %2")
                       .arg(kName, moved.join(QStringLiteral(", ")).replace(u'/', u'.'));
        }
    }
    Values out = resolve(movedOk ? text : original);
    // Not moved yet: settings.ini's values still apply, so a fixed cache limit doesn't
    // turn into Auto (and evict) over a permission problem. The environment still wins.
    if (!movedOk) {
        for (auto it = fromOld.cbegin(); it != fromOld.cend(); ++it) {
            const Setting *setting = find(it.key());
            if (!setting->env || qEnvironmentVariable(setting->env).trimmed().isEmpty())
                out.values.insert(it.key(), isDefault(*setting, it.value()) ? setting->defaultValue : it.value());
        }
    }
    out.readFailed = !canSave;
    out.log = log;
    out.warnings = warnings + out.warnings;
    return out;
}

void Writer::set(const QString &id, const QVariant &value) {
    QMutexLocker lock(&m_pendingMutex);
    m_pending.insert(id, value);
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
        if (!setting->env || qEnvironmentVariable(setting->env).trimmed().isEmpty())
            out.values.insert(it.key(), isDefault(*setting, it.value()) ? setting->defaultValue : it.value());
    }
    return out;
}

bool Writer::flushLocked(QString *error) {
    QHash<QString, QVariant> pending;
    {
        QMutexLocker lock(&m_pendingMutex);
        pending.swap(m_pending);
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
        if (!m_iniPath.isEmpty() && QFileInfo::exists(m_iniPath)) {
            QSettings ini(m_iniPath, QSettings::IniFormat);
            for (auto it = pending.cbegin(); it != pending.cend(); ++it)
                ini.remove(QString(it.key()).replace(u'.', u'/'));
            ini.sync();
        }
        return true;
    }
    if (error && !readError.isEmpty())
        *error = readError;
    else if (error && !safe)
        *error = QStringLiteral("Couldn't save the setting: %1 has a value Chitra can't safely edit "
                                "around (is one unfinished?)").arg(kName);
    // Kept for the next save, unless a newer value for the same setting came meanwhile.
    QMutexLocker lock(&m_pendingMutex);
    for (auto it = pending.cbegin(); it != pending.cend(); ++it)
        if (!m_pending.contains(it.key()))
            m_pending.insert(it.key(), it.value());
    return false;
}

} // namespace chitra::config
