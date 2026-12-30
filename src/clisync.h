// How current the catalog is that a command answers from, and the sync that keeps it so (#621): a read asks the
// library's chitra-sync for one when the last is too long ago, and leaves; `chitra sync` is its guest, and waits.
//
// chitra-sync has the last word on whether to sync now, and finishes a sync whoever leaves (#660). It writes
// sync-attempt beside the catalog when one came to nothing: why, and as the file's time when. Reads start none for a while after that.

#pragma once

#include <QJsonObject>
#include <QStringList>

#include "backendoptions.h"

namespace chitra::query {
class Catalog;
}

namespace cli {

// No sync that nobody waits for begins sooner than this after the last one.
constexpr int kSyncEverySec = 300;

// "synced_at" (ISO, or null) and "sync", for the "catalog" of every answer: docs/guide.md, "How current the
// answers are". Starts a sync if it is time for one, and waits for nothing.
QJsonObject freshness(const chitra::BackendOptions &paths, chitra::query::Catalog &catalog);
// For `chitra index-after-close --after-sync` (#759): waits as a guest of the library's server until the sync that reads
// the photos' changes has, if one does, but asks for no sync and starts no server. starter: the `chitra-sync sync`
// that asks for it, which is waited for first; 0: none. Whether the last sync is recent then; false once stopFd is readable.
bool waitForSync(const chitra::BackendOptions &paths, qint64 starter, int stopFd);
// One line on stderr when that is too long ago.
void noteAge(const QJsonObject &freshness);
// Adds "not_indexed" to it, and says so when there are any.
void addNotIndexed(QJsonObject *freshness, qint64 photos);

int runSync(const QStringList &args); // `chitra sync`; 1 when the library couldn't be brought up to date

} // namespace cli
