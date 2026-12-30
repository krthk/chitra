// Paths of this checkout, compiled into source_dir.cpp alone. As defines on every test file they
// kept ccache from sharing the longest compiles between worktrees.
#pragma once

#include <QString>

extern const char *const kSourceDir;
extern const char *const kSyncPython;
extern const char *const kNamingPython; // empty without a Python that has numpy

inline QString sourcePath(const char *relative) {
    return QString::fromUtf8(kSourceDir) + QLatin1Char('/') + QString::fromUtf8(relative);
}
