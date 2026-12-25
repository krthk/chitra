// How current the catalog is that a command answers from, and the sync that keeps it so (#621): `chitra sync`,
// which a read starts by itself, detached, when the last sync is too long ago.
//
// It is a guest of the library's chitra-sync, which has the last word on whether to sync now. It holds a lock on
// command-sync.lock beside the catalog while it runs. The file's time is when the last one began, and its
// text the reason when that one came to nothing: reads start none for a while after that either.

#pragma once

#include <QJsonObject>
#include <QStringList>

#include "backend.h"

namespace chitra::query {
class Catalog;
}

namespace cli {

// No sync that nobody waits for begins sooner than this after the last one.
constexpr int kSyncEverySec = 300;

// "synced_at" (ISO, or null) and "sync", for the "catalog" of every answer: docs/guide.md, "How current the
// answers are". Starts a sync if it is time for one, and waits for nothing.
QJsonObject freshness(const chitra::Backend::Options &paths, chitra::query::Catalog &catalog);
// One line on stderr when that is too long ago.
void noteAge(const QJsonObject &freshness);
// Adds "not_indexed" to it, and says so when there are any.
void addNotIndexed(QJsonObject *freshness, qint64 photos);

int runSync(const QStringList &args); // `chitra sync`; 1 when the library couldn't be brought up to date

} // namespace cli
