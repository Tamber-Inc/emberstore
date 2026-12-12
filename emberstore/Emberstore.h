#pragma once

// emberstore — transactional, thread-safe, Miro-backed on-disk storage.
//
//   Database              — a directory of typed stores, opened by name.
//   TransactionalDatabase — a Database whose writes wait for commit().
//   Document<T>           — one reflected value persisted as a whole JSON file.
//   Collection<T>         — Firestore-style documents keyed by external string id,
//                           kept as one JSON file or an indexed append-only log.
//   IndexedField<T>       — secondary lookup field descriptor for collections.
//   Query<T>              — where / orderBy / limit over a collection.
//
// All writes land atomically (temp + rename or framed checksummed appends,
// optionally fsync'd), so a crash never leaves a torn or empty file behind.

#include "Collection.h"
#include "Database.h"
#include "Document.h"
#include "IndexedField.h"
#include "Query.h"
#include "TransactionalDatabase.h"
