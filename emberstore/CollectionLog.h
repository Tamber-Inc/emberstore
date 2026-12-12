#pragma once

#include "CollectionBackend.h"
#include "LogFile.h"

#include <Miro/Reflect.h>

#include <algorithm>
#include <cstdint>
#include <optional>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

namespace emberstore::detail
{
// Compaction rewrites the log once its bytes pass this many times the bytes
// of the live documents, and it is at least the minimum size.
inline constexpr auto compactionFileToLiveByteRatio = std::uint64_t {2};
inline constexpr auto minimumFileBytesBeforeCompaction = std::uint64_t {1} << 20;

enum class LogOperationKind
{
    set,
    remove,
};

template <typename T>
struct LogOperation
{
    LogOperationKind op = LogOperationKind::set;
    std::string id;
    Miro::Omittable<T> value;

    MIRO_REFLECT(op, id, value)
};

// A collection kept as an append-only log of JSON lines (see LogFile), so a
// write appends one line instead of rewriting every document. Another
// process's instance catches up by reading only the lines added since its last
// read, and reads the whole file again only after a compaction.
//
//   {"format":"emberstore-log","generation":1,"version":1}
//   [{"id":"alice","op":"set","value":{"level":1,"name":"Alice"}}]
//   [{"id":"bob","op":"remove"},{"id":"cy","op":"set","value":{...}}]
//
// A write takes the inter-process lock, applies what others appended, cuts
// off a torn last line, appends its line with one write call and releases the
// lock; then it syncs as its Durability asks.
template <typename T>
class CollectionLog final : public CollectionBackend<T>
{
public:
    using Map = typename CollectionBackend<T>::Map;
    using Changes = typename CollectionBackend<T>::Changes;

    explicit CollectionLog(eacp::FilePath path)
        : file(std::move(path))
    {
    }

    const Map& peekDocuments() override
    {
        catchUpWithFile();
        return documents;
    }

    bool applyChanges(const Changes& changes, Durability durability) override
    {
        auto isCompacted = false;
        const auto isWritten = file.whileHoldingLock(
            [&]
            {
                catchUpWithFile();
                if (!file.prepareForAppend()
                    || !file.appendLine(makeBatchLine(changes)))
                {
                    return false;
                }
                applyToDocuments(changes);
                isCompacted = compactIfDeadWeightPassedThreshold();
                return true;
            });

        if (isWritten && !isCompacted)
            file.syncAfterWrite(durability);
        return isWritten;
    }

    bool refreshFromDisk() override { return catchUpWithFile(); }

    bool flush() override { return file.flush(); }

    bool compact() override
    {
        return file.whileHoldingLock(
            [this]
            {
                catchUpWithFile();
                if (!file.prepareForAppend())
                    return false;
                return replaceWithCompactedFile(makeLineHoldingEveryDocument());
            });
    }

    std::optional<LogActivity> getLogActivity() const override
    {
        return file.getActivity();
    }

    const eacp::FilePath& filePath() const override { return file.filePath(); }

private:
    using Operations = std::vector<LogOperation<T>>;

    bool catchUpWithFile()
    {
        auto unapplied = file.readUnappliedLines();
        if (!unapplied)
            return false;

        if (unapplied->isFullRead)
        {
            documents.clear();
            nextCompactionCheckByteCount = minimumFileBytesBeforeCompaction;
        }

        auto hasAppliedLine = false;
        auto remaining = std::string_view {unapplied->bytes};
        for (auto lineLength = remaining.find('\n');
             lineLength != std::string_view::npos;
             lineLength = remaining.find('\n'))
        {
            const auto line = remaining.substr(0, lineLength);
            remaining.remove_prefix(lineLength + 1);

            const auto batch = parseBatchLine(line);
            if (!batch)
            {
                // A bad last line is a write that never finished; the next
                // writer cuts it off. Anything after it makes it corruption.
                if (!remaining.empty())
                {
                    file.reportCorruptLine(
                        "not a JSON array of set and remove operations");
                }
                break;
            }

            applyOperations(Miro::createFromJSON<Operations>(*batch));
            file.markLineApplied(lineLength + 1);
            hasAppliedLine = true;
        }
        return unapplied->isFullRead || hasAppliedLine;
    }

    void applyOperations(Operations operations)
    {
        for (auto& operation: operations)
        {
            if (operation.op == LogOperationKind::remove)
            {
                documents.erase(operation.id);
                continue;
            }
            documents.insert_or_assign(std::move(operation.id),
                                       std::move(*operation.value));
        }
    }

    void applyToDocuments(const Changes& changes)
    {
        for (const auto& [id, change]: changes)
        {
            if (change)
                documents.insert_or_assign(id, *change);
            else
                documents.erase(id);
        }
    }

    static std::string makeBatchLine(const Changes& changes)
    {
        auto operations = Operations {};
        operations.reserve(changes.size());
        for (const auto& [id, change]: changes)
        {
            if (change)
                operations.push_back({LogOperationKind::set, id, *change});
            else
                operations.push_back({LogOperationKind::remove, id, {}});
        }
        return Miro::toJSONString(operations) + '\n';
    }

    // Empty when there are no documents, so the compacted file is the header.
    std::string makeLineHoldingEveryDocument() const
    {
        if (documents.empty())
            return {};

        auto operations = Operations {};
        operations.reserve(documents.size());
        for (const auto& [id, value]: documents)
            operations.push_back({LogOperationKind::set, id, value});
        return Miro::toJSONString(operations) + '\n';
    }

    // Measuring the live bytes means serializing every document, so it is
    // done only once the file has grown past what the last measure allowed.
    bool compactIfDeadWeightPassedThreshold()
    {
        if (file.getAppliedByteCount() < nextCompactionCheckByteCount)
            return false;

        auto line = makeLineHoldingEveryDocument();
        const auto largestFileForLiveBytes =
            std::uint64_t {line.size()} * compactionFileToLiveByteRatio;
        if (file.getAppliedByteCount() <= largestFileForLiveBytes)
        {
            nextCompactionCheckByteCount =
                std::max(minimumFileBytesBeforeCompaction, largestFileForLiveBytes);
            return false;
        }
        return replaceWithCompactedFile(line);
    }

    bool replaceWithCompactedFile(const std::string& line)
    {
        if (!file.replaceWithCompactedFile(line))
            return false;
        nextCompactionCheckByteCount =
            std::max(minimumFileBytesBeforeCompaction,
                     file.getAppliedByteCount() * compactionFileToLiveByteRatio);
        return true;
    }

    LogFile file;
    Map documents;
    std::uint64_t nextCompactionCheckByteCount = minimumFileBytesBeforeCompaction;
};
} // namespace emberstore::detail
