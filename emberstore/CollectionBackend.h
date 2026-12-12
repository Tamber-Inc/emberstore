#pragma once

#include "Document.h"
#include "LogFile.h"

#include <map>
#include <optional>
#include <string>
#include <utility>

namespace emberstore::detail
{
// Where a Collection keeps its documents: one JSON file rewritten whole on
// every write, or an append-only log (see CollectionLog.h).
template <typename T>
class CollectionBackend
{
public:
    using Map = std::map<std::string, T>;

    // Every write is a set of changes keyed by id; nullopt removes the id.
    using Changes = std::map<std::string, std::optional<T>>;

    virtual ~CollectionBackend() = default;

    virtual const Map& peekDocuments() = 0;
    virtual bool applyChanges(const Changes& changes, Durability durability) = 0;

    // Catches up with the file and says whether the documents changed.
    virtual bool refreshFromDisk() = 0;

    virtual bool flush() = 0;
    virtual bool compact() = 0;
    virtual std::optional<LogActivity> getLogActivity() const = 0;
    virtual const eacp::FilePath& filePath() const = 0;
};

template <typename T>
class WholeFileBackend final : public CollectionBackend<T>
{
public:
    using Map = typename CollectionBackend<T>::Map;
    using Changes = typename CollectionBackend<T>::Changes;

    WholeFileBackend(eacp::FilePath path, Durability durability)
        : document(std::move(path), durability)
    {
    }

    const Map& peekDocuments() override { return document.peek(); }

    bool applyChanges(const Changes& changes, Durability durability) override
    {
        const auto isWritten = document.mutate(
            [&](Map& all)
            {
                for (const auto& [id, change]: changes)
                {
                    if (change)
                        all.insert_or_assign(id, *change);
                    else
                        all.erase(id);
                }
            },
            durability);
        if (isWritten)
            stampAtLastRefresh = stampFile(document.filePath());
        return isWritten;
    }

    bool refreshFromDisk() override
    {
        const auto stamp = stampFile(document.filePath());
        if (stamp == stampAtLastRefresh)
            return false;
        stampAtLastRefresh = stamp;
        return true;
    }

    // Each write already synced as its durability asked, and there is no dead
    // weight in a file that is rewritten whole.
    bool flush() override { return true; }
    bool compact() override { return true; }

    std::optional<LogActivity> getLogActivity() const override
    {
        return std::nullopt;
    }

    const eacp::FilePath& filePath() const override { return document.filePath(); }

private:
    Document<Map> document;
    FileStamp stampAtLastRefresh;
};
} // namespace emberstore::detail
