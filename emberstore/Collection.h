#pragma once

#include "CollectionBackend.h"
#include "CollectionLog.h"
#include "Document.h"
#include "FileWatcher.h"
#include "Query.h"

#include <eacp/Core/Threads/ThreadUtils.h>

#include <cstddef>
#include <functional>
#include <map>
#include <memory>
#include <optional>
#include <string>
#include <utility>
#include <vector>

namespace emberstore
{
// How a collection keeps its documents on disk.
//
//   WholeFile — one JSON object under the id keys, rewritten atomically on
//     every write (see Document). Each write costs the whole collection.
//
//   AppendOnlyLog — JSON lines, one per committed write (see CollectionLog.h).
//     A write appends one line, and another process catches up by reading only
//     the new lines. The file is rewritten only by a compaction.
enum class Storage
{
    WholeFile,
    AppendOnlyLog,
};

// A collection of Miro-reflected documents keyed by a string id, in the shape
// of a Firestore collection: the id lives outside the document, so the stored
// type carries no key of its own. Persisted as one JSON object under the id
// keys, written atomically (see Document), or as an append-only log (see
// Storage); message-thread only.
//
//   auto users = db.collection<Profile>("users");
//   users.doc("alice").set({"Alice", 1});
//   auto alice = users.doc("alice").get();   // std::optional<Profile>
//   users.doc("alice").remove();
//
// Suited to modest collections — every document is held in memory.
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
                        Storage storage = Storage::WholeFile)
        : backend(makeBackend(std::move(path), durabilityToUse, storage))
        , durability(durabilityToUse)
    {
    }

    DocRef doc(std::string id) { return DocRef {*this, std::move(id)}; }

    std::optional<T> get(const std::string& id)
    {
        eacp::Threads::assertMainThread();
        const auto change = stagedChanges.find(id);
        if (change != stagedChanges.end())
            return change->second;

        const auto& all = backend->peekDocuments();
        const auto it = all.find(id);
        if (it == all.end())
            return std::nullopt;
        return it->second;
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

    // Syncs every write made so far to disk now. True at once for WholeFile,
    // whose writes are synced as they happen.
    bool flush()
    {
        eacp::Threads::assertMainThread();
        return backend->flush();
    }

    // Rewrites an append-only log as one line holding every document, which
    // also happens by itself once enough of the log is overwritten history.
    // True at once for WholeFile, which holds no history.
    bool compact()
    {
        eacp::Threads::assertMainThread();
        return backend->compact();
    }

    // What the append-only log has done; nullopt for WholeFile.
    std::optional<LogActivity> logActivity() const
    {
        eacp::Threads::assertMainThread();
        return backend->getLogActivity();
    }

    // Calls onExternalChange on the message thread whenever another process,
    // or another instance in this one, changes the file. An append-only log
    // reads only the new lines first; this instance's own writes call nothing.
    void watchForExternalChanges(std::function<void()> onExternalChange)
    {
        eacp::Threads::assertMainThread();
        auto& storage = *backend;
        storage.refreshFromDisk();
        watcher = std::make_unique<FileWatcher>(
            storage.filePath(),
            [&storage, onChange = std::move(onExternalChange)]
            {
                if (storage.refreshFromDisk())
                    onChange();
            });
    }

    const eacp::FilePath& filePath() const { return backend->filePath(); }

    bool contains(const std::string& id)
    {
        eacp::Threads::assertMainThread();
        const auto change = stagedChanges.find(id);
        if (change != stagedChanges.end())
            return change->second.has_value();
        const auto& all = backend->peekDocuments();
        return all.find(id) != all.end();
    }

    std::vector<std::string> ids()
    {
        eacp::Threads::assertMainThread();
        auto out = std::vector<std::string> {};
        visitEachVisibleDocument([&](const std::string& id, const T&)
                                 { out.push_back(id); });
        return out;
    }

    std::vector<T> values()
    {
        eacp::Threads::assertMainThread();
        auto out = std::vector<T> {};
        visitEachVisibleDocument([&](const std::string&, const T& value)
                                 { out.push_back(value); });
        return out;
    }

    // A query over every document — chain where / orderBy / limit, then get().
    Query<T> query() { return Query<T> {values()}; }

    // query().where(predicate), but filtered straight off the stored documents
    // so only the matches are copied rather than the whole collection.
    Query<T> where(const std::function<bool(const T&)>& predicate)
    {
        eacp::Threads::assertMainThread();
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
        eacp::Threads::assertMainThread();
        if (stagedChanges.empty())
            return backend->peekDocuments().size();

        auto count = std::size_t {0};
        visitEachVisibleDocument([&](const std::string&, const T&) { ++count; });
        return count;
    }

    bool empty()
    {
        eacp::Threads::assertMainThread();
        if (stagedChanges.empty())
            return backend->peekDocuments().empty();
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
        if (stagedChanges.empty())
            return true;

        const auto committed = backend->applyChanges(stagedChanges, durability);
        if (committed)
            stagedChanges.clear();
        return committed;
    }

    static std::unique_ptr<detail::CollectionBackend<T>>
        makeBackend(eacp::FilePath path, Durability durabilityToUse, Storage storage)
    {
        if (storage == Storage::AppendOnlyLog)
            return std::make_unique<detail::CollectionLog<T>>(std::move(path));
        return std::make_unique<detail::WholeFileBackend<T>>(std::move(path),
                                                             durabilityToUse);
    }

    bool writeChange(const std::string& id,
                     std::optional<T> change,
                     Durability durabilityOfThisWrite)
    {
        eacp::Threads::assertMainThread();
        if (writeMode == detail::WriteMode::StageUntilCommit)
        {
            stagedChanges.insert_or_assign(id, std::move(change));
            return true;
        }
        auto changes = StagedChanges {};
        changes.emplace(id, std::move(change));
        return backend->applyChanges(changes, durabilityOfThisWrite);
    }

    void discardStagedChanges() { stagedChanges.clear(); }
    bool hasStagedChanges() const { return !stagedChanges.empty(); }
    void stageWritesUntilCommit()
    {
        writeMode = detail::WriteMode::StageUntilCommit;
    }

    // Walks the stored and staged maps together in id order, so the result is
    // sorted by id without copying the stored map.
    template <typename Visitor>
    void visitEachVisibleDocument(Visitor&& visit)
    {
        auto change = stagedChanges.cbegin();
        for (const auto& [id, value]: backend->peekDocuments())
        {
            change = visitStagedChangesBefore(id, change, visit);
            if (change != stagedChanges.cend() && change->first == id)
                visitStagedChange(*change++, visit);
            else
                visit(id, value);
        }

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

    std::unique_ptr<detail::CollectionBackend<T>> backend;
    Durability durability;
    StagedChanges stagedChanges;
    detail::WriteMode writeMode = detail::WriteMode::CommitEachChange;
    std::unique_ptr<FileWatcher> watcher;
};
} // namespace emberstore
