// Temporary copies of photos and videos for other apps to open (#17): files of their own under
// the real name, readable only by the user, that nothing an app does can turn into a change to
// the cache.

#pragma once

#include <QString>

namespace chitra::handout {

// Nothing says when another app is done with a file, so copies outlive Chitra and go once
// nobody has changed them for a day.
constexpr qint64 kMaxAgeSecs = 24 * 3600;

// Where the app puts them: on disk, as a long video in /tmp or the runtime directory would sit
// in memory. $TMPDIR, else /var/tmp.
QString defaultRoot();

// Copies src into a new private directory under root, named fileName (sanitised already; its
// extension is corrected to what the file really is). Can be slow: not for the GUI thread.
// Returns the copy's path, or empty with an error and nothing left behind.
QString create(const QString &root, const QString &src, const QString &fileName, QString *error = nullptr);

// Removes a copy made by create(), with its directory.
void remove(const QString &copy);

// Removes the copies under root that nobody has changed for maxAgeSecs; returns how many.
int prune(const QString &root, qint64 maxAgeSecs = kMaxAgeSecs);

} // namespace chitra::handout
