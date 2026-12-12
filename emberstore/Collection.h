#pragma once

#include "CollectionBackend.h"
#include "CollectionLog.h"
#include "Document.h"
#include "FileWatcher.h"
#include "IndexedField.h"
#include "Query.h"

#include <algorithm>
#include <cstddef>
#include <functional>
#include <map>
#include <memory>
#include <mutex>
#include <optional>
#include <span>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

namespace emberstore
{
// How a collection keeps its documents on disk.
//
//   WholeFile — one JSON object under the id keys, rewritten atomically on
//     every write (see Document). Each write costs the whole collection.
//
//   AppendOnlyLog — framed, CRC32-checksummed log (<name>.log) paired with an
//     on-disk block index (<name>.idx). Lookups read O(1) blocks without
//     holding all documents in RAM, and compaction streams live records.
enum class Storage
{
    WholeFile,
    AppendOnlyLog,
};

// A thread-safe collection of Miro-reflected documents keyed by a string id, in
// the shape of a Firestore collection: the id lives outside the document, so the
// stored type carries no key of its own.
//
//   auto users = db.collection<Profile>("users");
//   users.doc("alice").set({"Alice", 1});
//   auto alice = users.doc("alice").get();   // std::optional<Profile>
//   users.doc("alice").remove();
template <typename T>
class Collection
{
public:
    using Map = std::map<std::string, T>;

    // A handle to one id — present or not — mirroring Firestore's doc ref.
    class DocRef
    {
    public:
        DocRef(Collection& ownerToUse, std::string idToUse)
            : owner(ownerToUse)
            , id(std::move(idToUse))
        {
        }

        std::optional<T> get() const { return owner.get(id); }
        bool set(const T& value) { return owner.set(id, value); }
        bool set(const T& value, Durability durability)
        {
            return owner.set(id, value, durability);
        }
        bool remove() { return owner.remove(id); }
        bool remove(Durability durability) { return owner.remove(id, durability); }
        bool exists() const { return owner.contains(id); }
        const std::string& key() const { return id; }

    private:
        Collection& owner;
        std::string id;
    };

    // path is the file itself: <name>.json for WholeFile and <name>.log for
    // AppendOnlyLog when a Database picks it.
    explicit Collection(eacp::FilePath path,
                        Durability durabilityToUse = Durability::Durable,
                        Storage storage = Storage::WholeFile,
                        std::vector<IndexedField<T>> indexedFields = {})
        : stateMutex(std::make_unique<std::recursive_mutex>())
        , backend(makeBackend(
              std::move(path), durabilityToUse, storage, std::move(indexedFields)))
        , durability(durabilityToUse)
    {
    }

    DocRef doc(std::string id) { return DocRef {*this, std::move(id)}; }

    std::optional<T> get(const std::string& id)
    {
        const auto guard = std::lock_guard {*stateMutex};
        const auto change = stagedChanges.find(id);
        if (change != stagedChanges.end())
            return change->second;
        return backend->get(id);
    }

    std::map<std::string, T> getMany(std::span<const std::string> ids)
    {
        const auto guard = std::lock_guard {*stateMutex};
        if (stagedChanges.empty())
            return backend->getMany(ids);

        auto results = std::map<std::string, T> {};
        auto unstaged = collectUnstagedIdsAndStagedHits(ids, results);
        if (!unstaged.empty())
        {
            for (auto& [id, value]: backend->getMany(unstaged))
                results.insert_or_assign(id, std::move(value));
        }
        return results;
    }

    std::vector<std::string> findKeysByField(std::string_view fieldName,
                                             std::string_view fieldValue)
    {
        const auto guard = std::lock_guard {*stateMutex};
        const auto& field = backend->getIndexedField(fieldName);
        auto keys = backend->findKeysByField(fieldName, fieldValue);
        if (stagedChanges.empty())
            return keys;

        keys.erase(std::remove_if(keys.begin(),
                                  keys.end(),
                                  [this](const std::string& id)
                                  { return stagedChanges.contains(id); }),
                   keys.end());
        for (const auto& [id, change]: stagedChanges)
        {
            if (!change)
                continue;
            const auto extracted = field.extractValue(*change);
            if (extracted && *extracted == fieldValue)
                keys.push_back(id);
        }
        std::sort(keys.begin(), keys.end());
        return keys;
    }

    std::vector<std::pair<std::string, T>>
        findEntriesByField(std::string_view fieldName, std::string_view fieldValue)
    {
        const auto guard = std::lock_guard {*stateMutex};
        const auto& field = backend->getIndexedField(fieldName);
        auto entries = backend->findEntriesByField(fieldName, fieldValue);
        if (stagedChanges.empty())
            return entries;

        entries.erase(
            std::remove_if(entries.begin(),
                           entries.end(),
                           [this](const auto& entry)
                           { return stagedChanges.contains(entry.first); }),
            entries.end());
        for (const auto& [id, change]: stagedChanges)
        {
            if (!change)
                continue;
            const auto extracted = field.extractValue(*change);
            if (extracted && *extracted == fieldValue)
                entries.emplace_back(id, *change);
        }
        std::sort(entries.begin(),
                  entries.end(),
                  [](const auto& a, const auto& b) { return a.first < b.first; });
        return entries;
    }

    // Visits every visible live (id, document) holding at most one T in memory
    // at a time on AppendOnlyLog, merging stagedChanges cleanly over disk.
    template <typename Visitor>
    void forEachDocument(Visitor&& visit)
    {
        const auto guard = std::lock_guard {*stateMutex};
        visitEachVisibleDocument(std::forward<Visitor>(visit));
    }

    // Stores `value` under `id`, replacing any document already there. In a
    // TransactionalDatabase it is staged instead and this returns true.
    bool set(const std::string& id, const T& value)
    {
        return set(id, value, durability);
    }

    // set, synced as durabilityOfThisWrite asks instead of the collection's
    // default. A staged change commits with the default.
    bool set(const std::string& id, const T& value, Durability durabilityOfThisWrite)
    {
        return writeChange(id, value, durabilityOfThisWrite);
    }

    bool remove(const std::string& id) { return remove(id, durability); }

    bool remove(const std::string& id, Durability durabilityOfThisWrite)
    {
        return writeChange(id, std::nullopt, durabilityOfThisWrite);
    }

    // Syncs every write made so far to disk now and checkpoints the sidecar
    // index on AppendOnlyLog. True at once for WholeFile.
    bool flush()
    {
        const auto guard = std::lock_guard {*stateMutex};
        return backend->flush();
    }

    // Streams live documents into a fresh log generation and sidecar index.
    // Releases the collection lock during Phase 1 streaming so concurrent
    // readers and writers stay responsive. True at once for WholeFile.
    bool compact()
    {
        auto lock = std::unique_lock {*stateMutex};
        return backend->compact(lock);
    }

    // What the append-only log has done; nullopt for WholeFile.
    std::optional<LogActivity> logActivity() const
    {
        const auto guard = std::lock_guard {*stateMutex};
        return backend->getLogActivity();
    }

    // Sidecar block index path for AppendOnlyLog; nullopt for WholeFile.
    std::optional<eacp::FilePath> indexFilePath() const
    {
        const auto guard = std::lock_guard {*stateMutex};
        return backend->indexFilePath();
    }

    // Calls onExternalChange on the message thread whenever another process,
    // or another instance in this one, changes the file. An append-only log
    // reads only the new frames first; this instance's own writes call nothing.
    void watchForExternalChanges(std::function<void()> onExternalChange)
    {
        const auto guard = std::lock_guard {*stateMutex};
        auto* const mutex = stateMutex.get();
        auto* const storage = backend.get();
        storage->refreshFromDisk();
        watcher = std::make_unique<FileWatcher>(
            storage->filePath(),
            [mutex, storage, onChange = std::move(onExternalChange)]
            {
                auto hasChanged = false;
                {
                    const auto callbackGuard = std::lock_guard {*mutex};
                    hasChanged = storage->refreshFromDisk();
                }
                if (hasChanged)
                    onChange();
            });
    }

    const eacp::FilePath& filePath() const { return backend->filePath(); }

    bool contains(const std::string& id)
    {
        const auto guard = std::lock_guard {*stateMutex};
        const auto change = stagedChanges.find(id);
        if (change != stagedChanges.end())
            return change->second.has_value();
        return backend->contains(id);
    }

    std::vector<std::string> ids()
    {
        const auto guard = std::lock_guard {*stateMutex};
        auto out = std::vector<std::string> {};
        visitEachVisibleDocument([&](const std::string& id, const T&)
                                 { out.push_back(id); });
        if (!backend->isOrderedByKey())
            std::sort(out.begin(), out.end());
        return out;
    }

    std::vector<T> values()
    {
        const auto guard = std::lock_guard {*stateMutex};
        auto out = std::vector<T> {};
        visitEachVisibleDocument([&](const std::string&, const T& value)
                                 { out.push_back(value); });
        return out;
    }

    std::vector<std::pair<std::string, T>> entries()
    {
        const auto guard = std::lock_guard {*stateMutex};
        auto out = std::vector<std::pair<std::string, T>> {};
        visitEachVisibleDocument([&](const std::string& id, const T& value)
                                 { out.emplace_back(id, value); });
        if (!backend->isOrderedByKey())
        {
            std::sort(out.begin(),
                      out.end(),
                      [](const auto& a, const auto& b)
                      { return a.first < b.first; });
        }
        return out;
    }

    // A query over every document — chain where / orderBy / limit, then get().
    Query<T> query() { return Query<T> {values()}; }

    // query().where(predicate), filtered straight off streamed documents so
    // only the matches are kept in memory.
    Query<T> where(const std::function<bool(const T&)>& predicate)
    {
        const auto guard = std::lock_guard {*stateMutex};
        auto matches = std::vector<T> {};
        visitEachVisibleDocument(
            [&](const std::string&, const T& value)
            {
                if (predicate(value))
                    matches.push_back(value);
            });
        return Query<T> {std::move(matches)};
    }

    std::size_t size()
    {
        const auto guard = std::lock_guard {*stateMutex};
        auto count = static_cast<std::int64_t>(backend->getDocumentCount());
        for (const auto& [id, change]: stagedChanges)
        {
            const auto existed = backend->contains(id);
            if (change && !existed)
                ++count;
            else if (!change && existed)
                --count;
        }
        return count > 0 ? static_cast<std::size_t>(count) : std::size_t {0};
    }

    bool empty()
    {
        const auto guard = std::lock_guard {*stateMutex};
        return size() == 0;
    }

private:
    template <typename Store>
    friend class detail::TransactionalStore;

    // A key mapped to nullopt is a staged remove.
    using StagedChanges = typename detail::CollectionBackend<T>::Changes;
    using StagedChange = typename StagedChanges::value_type;
    using StagedChangeIterator = typename StagedChanges::const_iterator;

    bool commitStagedChanges()
    {
        auto lock = std::unique_lock {*stateMutex};
        if (stagedChanges.empty())
            return true;

        const auto committed =
            backend->applyChanges(stagedChanges, durability, lock);
        if (committed)
            stagedChanges.clear();
        return committed;
    }

    static std::unique_ptr<detail::CollectionBackend<T>>
        makeBackend(eacp::FilePath path,
                    Durability durabilityToUse,
                    Storage storage,
                    std::vector<IndexedField<T>> indexedFields)
    {
        if (storage == Storage::AppendOnlyLog)
        {
            return std::make_unique<detail::CollectionLog<T>>(
                std::move(path), std::move(indexedFields));
        }
        return std::make_unique<detail::WholeFileBackend<T>>(
            std::move(path), durabilityToUse, std::move(indexedFields));
    }

    bool writeChange(const std::string& id,
                     std::optional<T> change,
                     Durability durabilityOfThisWrite)
    {
        auto lock = std::unique_lock {*stateMutex};
        if (writeMode == detail::WriteMode::StageUntilCommit)
        {
            stagedChanges.insert_or_assign(id, std::move(change));
            return true;
        }
        auto changes = StagedChanges {};
        changes.emplace(id, std::move(change));
        return backend->applyChanges(changes, durabilityOfThisWrite, lock);
    }

    void discardStagedChanges()
    {
        const auto guard = std::lock_guard {*stateMutex};
        stagedChanges.clear();
    }

    bool hasStagedChanges() const
    {
        const auto guard = std::lock_guard {*stateMutex};
        return !stagedChanges.empty();
    }

    void stageWritesUntilCommit()
    {
        const auto guard = std::lock_guard {*stateMutex};
        writeMode = detail::WriteMode::StageUntilCommit;
    }

    template <typename Visitor>
    void visitEachVisibleDocument(Visitor&& visit)
    {
        if (stagedChanges.empty())
        {
            backend->forEachDocument([&](const std::string& id, const T& value)
                                     { visit(id, value); });
            return;
        }

        if (backend->isOrderedByKey())
        {
            visitOrderedMergedDocuments(std::forward<Visitor>(visit));
            return;
        }

        backend->forEachDocument(
            [&](const std::string& id, const T& value)
            {
                if (!stagedChanges.contains(id))
                    visit(id, value);
            });
        for (const auto& change: stagedChanges)
            visitStagedChange(change, visit);
    }

    template <typename Visitor>
    void visitOrderedMergedDocuments(Visitor&& visit)
    {
        auto change = stagedChanges.cbegin();
        backend->forEachDocument(
            [&](const std::string& id, const T& value)
            {
                change = visitStagedChangesBefore(id, change, visit);
                if (change != stagedChanges.cend() && change->first == id)
                    visitStagedChange(*change++, visit);
                else
                    visit(id, value);
            });
        for (; change != stagedChanges.cend(); ++change)
            visitStagedChange(*change, visit);
    }

    template <typename Visitor>
    StagedChangeIterator visitStagedChangesBefore(const std::string& id,
                                                  StagedChangeIterator change,
                                                  Visitor& visit) const
    {
        for (; change != stagedChanges.cend() && change->first < id; ++change)
            visitStagedChange(*change, visit);
        return change;
    }

    template <typename Visitor>
    static void visitStagedChange(const StagedChange& change, Visitor& visit)
    {
        if (change.second)
            visit(change.first, *change.second);
    }

    std::vector<std::string>
        collectUnstagedIdsAndStagedHits(std::span<const std::string> ids,
                                        std::map<std::string, T>& outResults) const
    {
        auto unstaged = std::vector<std::string> {};
        unstaged.reserve(ids.size());
        for (const auto& id: ids)
        {
            const auto change = stagedChanges.find(id);
            if (change == stagedChanges.end())
                unstaged.push_back(id);
            else if (change->second)
                outResults.insert_or_assign(id, *change->second);
        }
        return unstaged;
    }

    mutable std::unique_ptr<std::recursive_mutex> stateMutex;
    std::unique_ptr<detail::CollectionBackend<T>> backend;
    Durability durability;
    StagedChanges stagedChanges;
    detail::WriteMode writeMode = detail::WriteMode::CommitEachChange;
    std::unique_ptr<FileWatcher> watcher;
};
} // namespace emberstore
