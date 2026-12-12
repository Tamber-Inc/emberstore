#pragma once

#include "Document.h"
#include "IndexedField.h"
#include "LogFile.h"

#include <cstddef>
#include <functional>
#include <map>
#include <mutex>
#include <optional>
#include <span>
#include <stdexcept>
#include <string>
#include <string_view>
#include <unordered_set>
#include <utility>
#include <vector>

namespace emberstore::detail
{
template <typename T>
void validateIndexedFields(const std::vector<IndexedField<T>>& fields)
{
    auto seen = std::unordered_set<std::string_view> {};
    for (const auto& field: fields)
    {
        if (field.name.empty() || !field.extractValue)
        {
            throw std::invalid_argument {
                "emberstore: indexed field requires a non-empty name and extractor"};
        }
        if (!seen.insert(field.name).second)
        {
            throw std::invalid_argument {
                "emberstore: duplicate indexed field name \"" + field.name + "\""};
        }
    }
}

template <typename T>
std::size_t findIndexedFieldPosition(const std::vector<IndexedField<T>>& fields,
                                     std::string_view fieldName)
{
    for (auto index = std::size_t {0}; index < fields.size(); ++index)
    {
        if (fields[index].name == fieldName)
            return index;
    }
    throw std::invalid_argument {"emberstore: unknown indexed field \""
                                 + std::string {fieldName} + "\""};
}

// Where a Collection keeps its documents: one JSON file rewritten whole on
// every write, or an indexed append-only log (see CollectionLog.h).
template <typename T>
class CollectionBackend
{
public:
    using Map = std::map<std::string, T>;

    // Every write is a set of changes keyed by id; nullopt removes the id.
    using Changes = std::map<std::string, std::optional<T>>;
    using DocumentVisitor = std::function<void(const std::string&, const T&)>;

    virtual ~CollectionBackend() = default;

    virtual std::optional<T> get(const std::string& id) = 0;
    virtual bool contains(const std::string& id) = 0;
    virtual std::size_t getDocumentCount() = 0;
    virtual std::map<std::string, T> getMany(std::span<const std::string> ids) = 0;
    virtual std::vector<std::string>
        findKeysByField(std::string_view fieldName, std::string_view fieldValue) = 0;
    virtual std::vector<std::pair<std::string, T>>
        findEntriesByField(std::string_view fieldName,
                           std::string_view fieldValue) = 0;
    virtual const IndexedField<T>&
        getIndexedField(std::string_view fieldName) const = 0;
    virtual void forEachDocument(const DocumentVisitor& visit) = 0;
    virtual bool isOrderedByKey() const = 0;

    virtual bool
        applyChanges(const Changes& changes,
                     Durability durability,
                     std::unique_lock<std::recursive_mutex>& collectionLock) = 0;

    // Catches up with the file and says whether the documents changed.
    virtual bool refreshFromDisk() = 0;

    virtual bool flush() = 0;
    virtual bool compact(std::unique_lock<std::recursive_mutex>& collectionLock) = 0;
    virtual std::optional<LogActivity> getLogActivity() const = 0;
    virtual std::optional<eacp::FilePath> indexFilePath() const = 0;
    virtual const eacp::FilePath& filePath() const = 0;
};

template <typename T>
class WholeFileBackend final : public CollectionBackend<T>
{
public:
    using Map = typename CollectionBackend<T>::Map;
    using Changes = typename CollectionBackend<T>::Changes;
    using DocumentVisitor = typename CollectionBackend<T>::DocumentVisitor;

    WholeFileBackend(eacp::FilePath path,
                     Durability durability,
                     std::vector<IndexedField<T>> indexedFieldsToUse = {})
        : document(std::move(path), durability)
        , indexedFields(std::move(indexedFieldsToUse))
    {
        validateIndexedFields(indexedFields);
    }

    std::optional<T> get(const std::string& id) override
    {
        const auto& all = document.peek();
        const auto it = all.find(id);
        if (it == all.end())
            return std::nullopt;
        return it->second;
    }

    bool contains(const std::string& id) override
    {
        const auto& all = document.peek();
        return all.find(id) != all.end();
    }

    std::size_t getDocumentCount() override { return document.peek().size(); }

    std::map<std::string, T> getMany(std::span<const std::string> ids) override
    {
        const auto& all = document.peek();
        auto found = std::map<std::string, T> {};
        for (const auto& id: ids)
        {
            const auto it = all.find(id);
            if (it != all.end())
                found.insert_or_assign(id, it->second);
        }
        return found;
    }

    std::vector<std::string> findKeysByField(std::string_view fieldName,
                                             std::string_view fieldValue) override
    {
        const auto fieldIndex = findIndexedFieldPosition(indexedFields, fieldName);
        const auto& extract = indexedFields[fieldIndex].extractValue;
        auto keys = std::vector<std::string> {};
        for (const auto& [id, value]: document.peek())
        {
            const auto extracted = extract(value);
            if (extracted && *extracted == fieldValue)
                keys.push_back(id);
        }
        return keys;
    }

    std::vector<std::pair<std::string, T>>
        findEntriesByField(std::string_view fieldName,
                           std::string_view fieldValue) override
    {
        const auto fieldIndex = findIndexedFieldPosition(indexedFields, fieldName);
        const auto& extract = indexedFields[fieldIndex].extractValue;
        auto entries = std::vector<std::pair<std::string, T>> {};
        for (const auto& [id, value]: document.peek())
        {
            const auto extracted = extract(value);
            if (extracted && *extracted == fieldValue)
                entries.emplace_back(id, value);
        }
        return entries;
    }

    const IndexedField<T>& getIndexedField(std::string_view fieldName) const override
    {
        const auto fieldIndex = findIndexedFieldPosition(indexedFields, fieldName);
        return indexedFields[fieldIndex];
    }

    void forEachDocument(const DocumentVisitor& visit) override
    {
        for (const auto& [id, value]: document.peek())
            visit(id, value);
    }

    bool isOrderedByKey() const override { return true; }

    bool applyChanges(const Changes& changes,
                      Durability durability,
                      std::unique_lock<std::recursive_mutex>&) override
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
    bool compact(std::unique_lock<std::recursive_mutex>&) override { return true; }

    std::optional<LogActivity> getLogActivity() const override
    {
        return std::nullopt;
    }

    std::optional<eacp::FilePath> indexFilePath() const override
    {
        return std::nullopt;
    }

    const eacp::FilePath& filePath() const override { return document.filePath(); }

private:
    Document<Map> document;
    std::vector<IndexedField<T>> indexedFields;
    FileStamp stampAtLastRefresh;
};
} // namespace emberstore::detail
