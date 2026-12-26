#include "buildinfo.h"

// Only this file is compiled with CHITRA_GIT_COMMIT (see CMakeLists.txt), so a new
// commit recompiles one small file instead of changing every file's command line.
QString chitra::buildVersion() {
    const QString version = QStringLiteral(CHITRA_VERSION), commit = QStringLiteral(CHITRA_GIT_COMMIT);
    return commit.isEmpty() ? version : QStringLiteral("%1 (%2)").arg(version, commit);
}

QString chitra::buildCommit() {
    return QStringLiteral(CHITRA_GIT_COMMIT);
}
