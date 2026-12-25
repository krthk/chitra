// User settings (F0.4, #6): $XDG_CONFIG_HOME/chitra/config.toml, a human-editable file
// that travels with dotfiles. settings.ini in the data directory keeps internal state
// only (window and view state, the sync pause, cache bookkeeping).
//
// Every setting is one entry in schema(): parsing, validation, environment overrides
// and saving all read from it. Precedence: environment variable > config.toml > default.
//
// The file is read with toml++ (Q31): a syntax error means none of it can be used, and
// the settings in force stay until it is fixed. A value of the wrong type, or a setting
// Chitra doesn't have, is reported and that setting keeps its default. Saving is Chitra's
// own: it changes only the line of the setting being changed, so the user's comments,
// order and formatting survive, and a file toml++ can't read is never rewritten.

#pragma once

#include <QHash>
#include <QMutex>
#include <QString>
#include <QStringList>
#include <QVariant>
#include <QVector>

namespace chitra::config {

// Choice: one of a fixed list of words, written as a string in config.toml.
enum class Type { Bool, Number, Choice };

struct Setting {
    QString id; // "table.key", as written in config.toml
    Type type = Type::Bool;
    QVariant defaultValue; // null: unset (cache.limit_gb unset means Auto)
    double min = 0; // Number only: the smallest valid value
    const char *env = nullptr; // overrides the file when set
    bool live = false; // applies as soon as it changes; otherwise at the next start
    const char *help = nullptr; // one sentence, printed above the setting by defaultsText()
    QStringList choices = {}; // Choice only: the valid values; defaultValue is one of them
    double max = 0; // Number only: the largest valid value; 0: no limit
};

const QVector<Setting> &schema();
const Setting *find(const QString &id);

// Whether the environment sets this setting, which then wins over config.toml and can't be
// changed in the app. An empty variable doesn't count, nor does a word a Choice doesn't have.
bool setByEnvironment(const Setting &setting);

struct Values {
    QHash<QString, QVariant> values; // effective value of every schema id
    QStringList warnings; // one line per problem, e.g. "config.toml line 3: …"
    QStringList log; // what load() did, for Diagnostics
    bool readFailed = false; // config.toml exists but couldn't be read, or has a syntax error
    QVariant value(const QString &id) const { return values.value(id); }
};

// Effective values for config.toml text: environment, then the text, then defaults.
Values resolve(const QString &text);

// A commented config.toml listing every setting at its default, with what it does and
// its environment variable. Every setting line is commented out, so the text is safe to
// leave in place: a default Chitra changes later still reaches the user. Uncommenting a
// line (it starts with "#" straight before the key) gives that setting its default;
// cache.limit_gb has none, so its line shows 0, which means Auto.
// Printed by `chitra config --print-defaults`.
QString defaultsText();

// text with id set to value, touching only that setting's line (or adding one under its
// table). A null value, or the default, removes the setting so the default applies.
QString withValue(const QString &text, const QString &id, const QVariant &value);

// The startup read. First moves the user settings an older Chitra kept in iniPath
// (settings.ini) into path, once: values the file doesn't set yet are added, and each
// key leaves settings.ini only after the file holding it is saved. If saving fails,
// nothing is removed and the moved values still apply for this run.
Values load(const QString &path, const QString &iniPath);

// Reads path, or empty text when it doesn't exist. error is set when it exists but
// can't be read.
QString readText(const QString &path, QString *error = nullptr);

enum class Created { New, Existed, Failed };

// Writes bytes to a new file at path, which appears whole, with the permissions a save
// gives a new file. Never replaces anything: a file already there, even one that appears
// while this runs, is left as it is (Existed). A symlink to nothing (dotfiles) gets its
// target created, as a save would. Failed sets error.
Created createFile(const QString &path, const QByteArray &bytes, QString *error);

// Saves settings changed in the app, off the GUI thread. set() records the newest value
// per setting; flush() writes everything recorded so far through a temporary file and
// rename, so an interrupted save leaves the previous file whole. Concurrent flushes are
// serialised and the newest value always wins.
class Writer {
public:
    // iniPath: settings.ini, whose old key for a setting a save supersedes.
    Writer(const QString &path, const QString &iniPath) : m_path(path), m_iniPath(iniPath) {}
    const QString &path() const { return m_path; }
    void set(const QString &id, const QVariant &value);
    // False with error set when the file couldn't be read or saved, or an edit wouldn't
    // count as written (a syntax error, cache = { … }); the values wait.
    bool flush(QString *error = nullptr);
    // Whether a value given to set() hasn't reached the file yet: waiting, or in a save that
    // is still running.
    bool hasPending();
    // load(path, iniPath) after saving what is pending, serialised with saves. Values
    // still waiting to be saved count over what the file says.
    Values reload();
    // For "Open config file" (Q34): createFile(path, defaultsText()), then what is pending
    // saved into the file, all under the save lock, so the editor gets current values and
    // neither replaces the other's file.
    Created createDefaults(QString *error);

private:
    bool flushLocked(QString *error);

    const QString m_path;
    const QString m_iniPath;
    QMutex m_pendingMutex;
    QHash<QString, QVariant> m_pending;
    bool m_saving = false; // under m_pendingMutex: a save holds values taken from m_pending
    QMutex m_fileMutex;
};

} // namespace chitra::config
