#pragma once

// emberstore — transactional, Miro-backed on-disk storage.
//
//   Database      — a directory of typed stores, opened by name.
//   TransactionalDatabase — a Database whose writes wait for commit().
//   Document<T>   — one reflected value persisted as a whole JSON file.
//   Collection<T> — Firestore-style documents keyed by external string id, kept
//                   as one JSON file or as an append-only log (Storage).
//   Query<T>      — where / orderBy / limit over a collection.
//
// All write atomically (temp + rename, optionally fsync'd), so a crash never
// leaves a torn or empty file behind. Message-thread only.

#include "Collection.h"
#include "Database.h"
#include "Document.h"
#include "Query.h"
#include "TransactionalDatabase.h"
