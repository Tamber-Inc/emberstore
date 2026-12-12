#pragma once

#include "Collection.h"
#include "Document.h"
#include "IndexedField.h"

#include <string>
#include <string_view>
#include <utility>
#include <vector>

namespace emberstore
{
// An embedded document database rooted at a directory: point it at a folder and
// ask for typed stores by name, each its own file under the root.
//
//   auto db = Database {configDir};
//   auto settings = db.document<Settings>("settings");  // <root>/settings.json
//   auto users    = db.collection<Profile>("users");    // <root>/users.json
//   users.doc("alice").set({"Alice", 1});
//
// A thin handle factory — the returned stores own the IO and are thread-safe.
// Every write through them commits at once; TransactionalDatabase hands out the
// same stores with their writes staged until commit().
//
// Collections are whole JSON files unless the database is opened with
// Storage::AppendOnlyLog, which keeps each one as <root>/<name>.log with a
// sidecar <root>/<name>.idx index:
//
//   auto db = Database {configDir, Durability::Atomic, Storage::AppendOnlyLog};
//   auto users = db.collection<Profile>("users");      // <root>/users.log
class Database
{
public:
    explicit Database(eacp::FilePath rootToUse,
                      Durability durabilityToUse = Durability::Durable,
                      Storage collectionStorageToUse = Storage::WholeFile)
        : root(std::move(rootToUse))
        , durability(durabilityToUse)
        , collectionStorage(collectionStorageToUse)
    {
    }

    template <typename T>
    Document<T> document(std::string_view name) const
    {
        return Document<T> {fileFor(name, wholeFileExtension), durability};
    }

    template <typename T>
    Collection<T> collection(std::string_view name,
                             std::vector<IndexedField<T>> indexedFields = {}) const
    {
        return Collection<T> {fileForCollection(name),
                              durability,
                              collectionStorage,
                              std::move(indexedFields)};
    }

    const eacp::FilePath& directory() const { return root; }

private:
    static constexpr auto wholeFileExtension = std::string_view {".json"};
    static constexpr auto logExtension = std::string_view {".log"};

    eacp::FilePath fileForCollection(std::string_view name) const
    {
        if (collectionStorage == Storage::AppendOnlyLog)
            return fileFor(name, logExtension);
        return fileFor(name, wholeFileExtension);
    }

    eacp::FilePath fileFor(std::string_view name, std::string_view extension) const
    {
        return root / (std::string {name} + std::string {extension});
    }

    eacp::FilePath root;
    Durability durability;
    Storage collectionStorage;
};
} // namespace emberstore
