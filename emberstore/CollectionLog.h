#pragma once

#include "CollectionBackend.h"
#include "IndexedLogStore.h"

#include <Miro/Reflect.h>

#include <algorithm>
#include <cstdio>
#include <map>
#include <mutex>
#include <optional>
#include <span>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

namespace emberstore::detail
{
template <typename T>
std::uint64_t computeSchemaHashForFields(const std::vector<IndexedField<T>>& fields)
{
    auto names = std::vector<std::string> {};
    names.reserve(fields.size());
    for (const auto& field: fields)
        names.push_back(field.name);
    return computeSchemaHash(names);
}

// Thin typed layer over IndexedLogStore. Handles Miro JSON serialization and
// secondary field extraction while IndexedLogStore manages framing, block
// indexing, bounded deltas, and two-phase streaming compaction.
template <typename T>
class CollectionLog final : public CollectionBackend<T>
{
public:
    using Changes = typename CollectionBackend<T>::Changes;
    using DocumentVisitor = typename CollectionBackend<T>::DocumentVisitor;

    explicit CollectionLog(eacp::FilePath path,
                           std::vector<IndexedField<T>> indexedFieldsToUse = {})
        : indexedFields(validateAndAdoptFields(std::move(indexedFieldsToUse)))
        , store(std::move(path), buildSchema())
    {
    }

    std::optional<T> get(const std::string& id) override
    {
        const auto json = store.readRecordJson({id});
        if (!json)
            return std::nullopt;
        return decodeOrReportCorrupt({*json});
    }

    bool contains(const std::string& id) override { return store.containsKey({id}); }

    std::size_t getDocumentCount() override { return store.getLiveDocumentCount(); }

    std::map<std::string, T> getMany(std::span<const std::string> ids) override
    {
        auto results = std::map<std::string, T> {};
        store.readManyRecords(ids,
                              [&](const RecordCallbackView& record)
                              {
                                  auto decoded =
                                      decodeOrReportCorrupt({record.json});
                                  if (!decoded)
                                      return false;
                                  results.insert_or_assign(std::string {record.id},
                                                           std::move(*decoded));
                                  return true;
                              });
        return results;
    }

    std::vector<std::string> findKeysByField(std::string_view fieldName,
                                             std::string_view fieldValue) override
    {
        const auto fieldIndex = findIndexedFieldPosition(indexedFields, fieldName);
        auto keys = std::vector<std::string> {};
        visitMatchingFieldEntries({fieldIndex, fieldValue},
                                  [&](std::string id, T&&)
                                  { keys.push_back(std::move(id)); });
        std::sort(keys.begin(), keys.end());
        return keys;
    }

    std::vector<std::pair<std::string, T>>
        findEntriesByField(std::string_view fieldName,
                           std::string_view fieldValue) override
    {
        const auto fieldIndex = findIndexedFieldPosition(indexedFields, fieldName);
        auto entries = std::vector<std::pair<std::string, T>> {};
        visitMatchingFieldEntries(
            {fieldIndex, fieldValue},
            [&](std::string id, T&& value)
            { entries.emplace_back(std::move(id), std::move(value)); });
        std::sort(entries.begin(),
                  entries.end(),
                  [](const auto& a, const auto& b) { return a.first < b.first; });
        return entries;
    }

    const IndexedField<T>& getIndexedField(std::string_view fieldName) const override
    {
        const auto fieldIndex = findIndexedFieldPosition(indexedFields, fieldName);
        return indexedFields[fieldIndex];
    }

    void forEachDocument(const DocumentVisitor& visit) override
    {
        store.forEachLiveRecord(
            [&](const RecordCallbackView& record)
            {
                const auto decoded = decodeOrReportCorrupt({record.json});
                if (!decoded)
                    return false;
                visit(std::string {record.id}, *decoded);
                return true;
            });
    }

    bool isOrderedByKey() const override { return false; }

    bool
        applyChanges(const Changes& changes,
                     Durability durability,
                     std::unique_lock<std::recursive_mutex>& collectionLock) override
    {
        if (changes.empty())
            return true;

        auto commit = PreparedBatchCommit {};
        commit.durability = durability;
        if (!serializeChangesBatch(changes, commit))
        {
            std::fprintf(stderr,
                         "emberstore: a document record exceeded the 16 MiB "
                         "record limit for %s\n",
                         store.filePath().str().c_str());
            return false;
        }
        return store.applyPreparedBatch(commit, collectionLock);
    }

    bool refreshFromDisk() override { return store.catchUpWithFile(); }
    bool flush() override { return store.flush(); }

    bool compact(std::unique_lock<std::recursive_mutex>& collectionLock) override
    {
        return store.compact(collectionLock);
    }

    std::optional<LogActivity> getLogActivity() const override
    {
        return store.getLogActivity();
    }

    std::optional<eacp::FilePath> indexFilePath() const override
    {
        return store.indexFilePath();
    }

    const eacp::FilePath& filePath() const override { return store.filePath(); }

private:
    struct FieldLookupInput
    {
        std::size_t fieldIndex = 0;
        std::string_view fieldValue;
    };

    static std::vector<IndexedField<T>>
        validateAndAdoptFields(std::vector<IndexedField<T>> fields)
    {
        validateIndexedFields(fields);
        return fields;
    }

    IndexedLogSchema buildSchema() const
    {
        auto schema = IndexedLogSchema {};
        schema.schemaHash = computeSchemaHashForFields(indexedFields);
        schema.secondaryFieldCount =
            static_cast<std::uint16_t>(indexedFields.size());
        schema.validateRecordJson = [](std::string_view jsonText)
        { return parseTypedRecordJson<T>(jsonText).has_value(); };
        if (!indexedFields.empty())
        {
            schema.extractSecondaryHashes =
                [this](std::string_view jsonText, const SecondaryEmitCallback& emit)
            { return extractSecondaryHashesFromJson({jsonText}, emit); };
        }
        return schema;
    }

    bool extractSecondaryHashesFromJson(const ByteText& jsonText,
                                        const SecondaryEmitCallback& emit) const
    {
        const auto parsed = parseTypedRecordJson<T>(jsonText.text);
        if (!parsed)
            return false;
        for (auto idx = std::size_t {0}; idx < indexedFields.size(); ++idx)
        {
            const auto extracted = indexedFields[idx].extractValue(*parsed);
            if (extracted)
                emit(idx, computeHash64({*extracted}));
        }
        return true;
    }

    std::optional<T> decodeOrReportCorrupt(const ByteText& jsonText)
    {
        auto decoded = parseTypedRecordJson<T>(jsonText.text);
        if (!decoded)
            store.reportCorruptRead({"record JSON failed validation on read"});
        return decoded;
    }

    template <typename Emit>
    void visitMatchingFieldEntries(const FieldLookupInput& lookup, Emit&& emit)
    {
        const auto& extractor = indexedFields[lookup.fieldIndex].extractValue;
        const auto query = SecondarySearchQuery {lookup.fieldIndex,
                                                 computeHash64({lookup.fieldValue})};
        store.visitSecondaryCandidates(
            query,
            [&](const RecordCallbackView& record)
            {
                auto decoded = decodeOrReportCorrupt({record.json});
                if (!decoded)
                    return false;
                const auto extracted = extractor(*decoded);
                if (extracted && *extracted == lookup.fieldValue)
                    emit(std::string {record.id}, std::move(*decoded));
                return true;
            });
    }

    bool appendPreparedSetRecord(const ByteText& id,
                                 const T& value,
                                 PreparedBatchCommit& outCommit,
                                 PreparedRecordEntry& outEntry) const
    {
        const auto compactJson = Miro::toJSONString(value);
        if (!appendSetRecord(outCommit.payload, {id.text, compactJson}))
            return false;
        for (auto idx = std::size_t {0}; idx < indexedFields.size(); ++idx)
        {
            const auto extracted = indexedFields[idx].extractValue(value);
            if (extracted)
                outEntry.secondaryHashes.emplace_back(idx,
                                                      computeHash64({*extracted}));
        }
        return true;
    }

    bool serializeChangesBatch(const Changes& changes,
                               PreparedBatchCommit& outCommit) const
    {
        outCommit.records.reserve(changes.size());
        for (const auto& [id, change]: changes)
        {
            auto entry = PreparedRecordEntry {};
            entry.id = id;
            entry.isSet = change.has_value();
            entry.offsetInPayload = outCommit.payload.size();

            const auto ok =
                change ? appendPreparedSetRecord({id}, *change, outCommit, entry)
                       : appendRemoveRecord(outCommit.payload, {id});
            if (!ok)
                return false;

            entry.byteLength = static_cast<std::uint32_t>(outCommit.payload.size()
                                                          - entry.offsetInPayload);
            outCommit.records.push_back(std::move(entry));
        }
        return true;
    }

    std::vector<IndexedField<T>> indexedFields;
    IndexedLogStore store;
};
} // namespace emberstore::detail
