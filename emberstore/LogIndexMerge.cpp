#include "LogIndex.h"

#include <eacp/Core/Utils/StdPath.h>

#include <algorithm>
#include <filesystem>
#include <fstream>
#include <system_error>

namespace emberstore::detail
{
namespace
{
namespace fs = std::filesystem;

struct HashMatchCandidate
{
    std::uint64_t packedSpan = 0;
    std::size_t deltaBegin = 0;
    std::size_t deltaEnd = 0;
};

struct ReplacedOffsetLookup
{
    const LogIndex* baseIndex = nullptr;
    const LogFileReader* logReader = nullptr;
    const std::vector<DeltaPrimaryEntry>* primaryEntries = nullptr;
};

struct MergeStats
{
    std::uint64_t slotCount = 0;
    std::uint64_t byteSum = 0;
};

struct SpanRemap
{
    std::uint64_t oldPackedSpan = 0;
    std::uint64_t newPackedSpan = 0;
};

struct TableMergeInput
{
    const LogIndex* baseIndex = nullptr;
    std::size_t tableIndex = 0;
    const std::vector<std::uint64_t>* replacedOffsets = nullptr;
    const std::vector<IndexSlot>* deltaSlots = nullptr;
    const std::vector<SpanRemap>* remaps = nullptr;
};

struct CompactBatchRecord
{
    std::size_t remapIndex = 0;
    std::uint64_t relativeOffset = 0;
    std::uint32_t byteLength = 0;
};

struct CompactionLogWriteState
{
    std::ofstream output;
    std::uint64_t bytesWritten = 0;
    std::uint64_t liveRecordCount = 0;
    std::uint64_t liveRecordBytes = 0;
    std::uint64_t lastFrameOffset = 0;
    std::uint32_t lastFrameCrc32 = 0;
};

struct StreamMergeState
{
    std::size_t deltaIndex = 0;
    bool failed = false;
    IndexFileWriter* writer = nullptr;
    MergeStats* stats = nullptr;
};

struct PackedSpanKey
{
    std::uint64_t value = 0;
};

void removeFileQuietly(const eacp::FilePath& path)
{
    auto ignored = std::error_code {};
    fs::remove(eacp::toStdPath(path), ignored);
}

bool collectHashCandidatesFromBase(const ReplacedOffsetLookup& lookup,
                                   std::vector<HashMatchCandidate>& outCandidates)
{
    const auto& entries = *lookup.primaryEntries;
    auto deltaIdx = std::size_t {0};
    return lookup.baseIndex->streamTableSlots(
        0,
        [&](const IndexSlot& baseSlot)
        {
            while (deltaIdx < entries.size()
                   && entries[deltaIdx].keyHash < baseSlot.hash)
            {
                ++deltaIdx;
            }
            if (deltaIdx >= entries.size()
                || entries[deltaIdx].keyHash != baseSlot.hash)
            {
                return true;
            }
            auto deltaEnd = deltaIdx;
            while (deltaEnd < entries.size()
                   && entries[deltaEnd].keyHash == baseSlot.hash)
            {
                ++deltaEnd;
            }
            outCandidates.push_back({baseSlot.packedSpan, deltaIdx, deltaEnd});
            return true;
        });
}

bool doesRecordMatchAnyDeltaId(const ByteText& recordId,
                               const std::vector<DeltaPrimaryEntry>& entries,
                               const HashMatchCandidate& candidate)
{
    for (auto idx = candidate.deltaBegin; idx < candidate.deltaEnd; ++idx)
    {
        if (entries[idx].id == recordId.text)
            return true;
    }
    return false;
}

bool resolveCandidateOffsets(const ReplacedOffsetLookup& lookup,
                             std::vector<HashMatchCandidate>& candidates,
                             std::vector<std::uint64_t>& outReplaced)
{
    std::sort(candidates.begin(),
              candidates.end(),
              [](const HashMatchCandidate& a, const HashMatchCandidate& b)
              { return a.packedSpan < b.packedSpan; });

    auto logBuffer = SequentialLogBuffer {*lookup.logReader};
    for (const auto& candidate: candidates)
    {
        const auto span = unpackRecordSpan(candidate.packedSpan);
        const auto raw = logBuffer.readSpan(span);
        const auto parsed = raw ? parseRecordLine({*raw}) : std::nullopt;
        if (!parsed)
            return false;
        if (doesRecordMatchAnyDeltaId(
                {parsed->id}, *lookup.primaryEntries, candidate))
        {
            outReplaced.push_back(span.offset);
        }
    }
    return true;
}

std::optional<std::vector<std::uint64_t>>
    collectReplacedBaseOffsets(const ReplacedOffsetLookup& lookup)
{
    auto replaced = std::vector<std::uint64_t> {};
    if (lookup.baseIndex == nullptr || lookup.primaryEntries->empty())
        return replaced;
    if (lookup.logReader == nullptr)
        return std::nullopt;

    auto candidates = std::vector<HashMatchCandidate> {};
    if (!collectHashCandidatesFromBase(lookup, candidates))
        return std::nullopt;
    if (candidates.empty())
        return replaced;
    if (!resolveCandidateOffsets(lookup, candidates, replaced))
        return std::nullopt;
    return replaced;
}

std::uint64_t lookupRemappedSpan(const std::vector<SpanRemap>* remaps,
                                 const PackedSpanKey& oldSpan)
{
    if (remaps == nullptr)
        return oldSpan.value;
    const auto it = std::lower_bound(remaps->begin(),
                                     remaps->end(),
                                     oldSpan.value,
                                     [](const SpanRemap& remap, std::uint64_t key)
                                     { return remap.oldPackedSpan < key; });
    if (it == remaps->end() || it->oldPackedSpan != oldSpan.value)
        return 0;
    return it->newPackedSpan;
}

bool emitRemappedSlot(const TableMergeInput& input,
                      const IndexSlot& rawSlot,
                      IndexFileWriter& writer,
                      MergeStats& stats)
{
    const auto finalSpan = lookupRemappedSpan(input.remaps, {rawSlot.packedSpan});
    if (finalSpan == 0)
        return false;
    if (!writer.appendSlot({rawSlot.hash, finalSpan}))
        return false;
    ++stats.slotCount;
    stats.byteSum += unpackRecordSpan(finalSpan).byteLength;
    return true;
}

bool isOffsetReplaced(const std::vector<std::uint64_t>& replacedOffsets,
                      const PackedSpanKey& spanKey)
{
    if (replacedOffsets.empty())
        return false;
    const auto offset = unpackRecordSpan(spanKey.value).offset;
    return std::binary_search(
        replacedOffsets.begin(), replacedOffsets.end(), offset);
}

bool mergeOneBaseSlot(const TableMergeInput& input,
                      const IndexSlot& baseSlot,
                      StreamMergeState& state)
{
    if (isOffsetReplaced(*input.replacedOffsets, {baseSlot.packedSpan}))
        return true;

    const auto& deltaSlots = *input.deltaSlots;
    while (state.deltaIndex < deltaSlots.size()
           && isIndexSlotBefore(deltaSlots[state.deltaIndex], baseSlot))
    {
        if (!emitRemappedSlot(
                input, deltaSlots[state.deltaIndex++], *state.writer, *state.stats))
        {
            state.failed = true;
            return false;
        }
    }
    if (!emitRemappedSlot(input, baseSlot, *state.writer, *state.stats))
    {
        state.failed = true;
        return false;
    }
    return true;
}

bool streamBaseTableMerged(const TableMergeInput& input, StreamMergeState& state)
{
    if (input.baseIndex == nullptr)
        return true;
    const auto ok = input.baseIndex->streamTableSlots(
        input.tableIndex,
        [&](const IndexSlot& baseSlot)
        { return mergeOneBaseSlot(input, baseSlot, state); });
    return ok && !state.failed;
}

bool mergeTableIntoWriter(const TableMergeInput& input,
                          IndexFileWriter& writer,
                          MergeStats& stats)
{
    if (!writer.beginTable())
        return false;

    auto state = StreamMergeState {0, false, &writer, &stats};
    if (!streamBaseTableMerged(input, state))
        return false;

    const auto& deltaSlots = *input.deltaSlots;
    while (state.deltaIndex < deltaSlots.size())
    {
        if (!emitRemappedSlot(input, deltaSlots[state.deltaIndex++], writer, stats))
            return false;
    }
    return writer.finishTable();
}

struct PrimarySlotBuildResult
{
    std::vector<IndexSlot> slots;
    bool hadAnyRemove = false;
};

PrimarySlotBuildResult
    buildSortedLivePrimarySlots(const std::vector<DeltaPrimaryEntry>& entries)
{
    auto result = PrimarySlotBuildResult {};
    result.slots.reserve(entries.size());
    for (const auto& entry: entries)
    {
        if (entry.span)
            result.slots.push_back({entry.keyHash, packRecordSpan(*entry.span)});
        else
            result.hadAnyRemove = true;
    }
    std::sort(result.slots.begin(), result.slots.end(), isIndexSlotBefore);
    return result;
}

std::vector<IndexSlot>
    buildSortedSecondarySlots(const std::vector<DeltaSecondaryEntry>& entries)
{
    auto slots = std::vector<IndexSlot> {};
    slots.reserve(entries.size());
    for (const auto& entry: entries)
        slots.push_back({entry.valueHash, packRecordSpan(entry.span)});
    std::sort(slots.begin(), slots.end(), isIndexSlotBefore);
    return slots;
}

struct SecondaryTablesMergeSpec
{
    const LogIndex* baseIndex = nullptr;
    const std::vector<std::uint64_t>* replacedOffsets = nullptr;
    const std::vector<std::vector<DeltaSecondaryEntry>>* secondaryEntries = nullptr;
    const std::vector<SpanRemap>* remaps = nullptr;
};

bool mergeAllSecondaryTables(const SecondaryTablesMergeSpec& spec,
                             IndexFileWriter& writer)
{
    const auto fieldCount = spec.secondaryEntries->size();
    for (auto fieldIdx = std::size_t {0}; fieldIdx < fieldCount; ++fieldIdx)
    {
        const auto deltaSec =
            buildSortedSecondarySlots((*spec.secondaryEntries)[fieldIdx]);
        auto secStats = MergeStats {};
        const auto secInput = TableMergeInput {spec.baseIndex,
                                               1 + fieldIdx,
                                               spec.replacedOffsets,
                                               &deltaSec,
                                               spec.remaps};
        if (!mergeTableIntoWriter(secInput, writer, secStats))
            return false;
    }
    return true;
}

bool flushCompactionBatch(std::string& framePayload,
                          std::vector<CompactBatchRecord>& batch,
                          std::vector<SpanRemap>& remaps,
                          CompactionLogWriteState& writeState)
{
    if (batch.empty())
        return true;

    const auto recordCount = static_cast<std::uint32_t>(batch.size());
    const auto frameCrc = computeCrc32Text({framePayload});
    auto header = FrameHeader {};
    header.payloadByteCount = framePayload.size();
    header.crc32 = frameCrc;
    header.recordCount = recordCount;
    const auto headerLine = makeFrameHeaderLine(header);

    const auto frameStart = writeState.bytesWritten;
    const auto payloadStart = frameStart + headerLine.size();
    writeState.output.write(headerLine.data(),
                            static_cast<std::streamsize>(headerLine.size()));
    writeState.output.write(framePayload.data(),
                            static_cast<std::streamsize>(framePayload.size()));
    if (!writeState.output)
        return false;

    for (const auto& item: batch)
    {
        const auto newSpan =
            RecordSpan {payloadStart + item.relativeOffset, item.byteLength};
        remaps[item.remapIndex].newPackedSpan = packRecordSpan(newSpan);
        ++writeState.liveRecordCount;
        writeState.liveRecordBytes += item.byteLength;
    }

    writeState.lastFrameOffset = frameStart;
    writeState.lastFrameCrc32 = frameCrc;
    writeState.bytesWritten = payloadStart + framePayload.size();
    framePayload.clear();
    batch.clear();
    return true;
}

bool collectBaseLiveRemaps(const CompactionPhase1Request& request,
                           const std::vector<std::uint64_t>& replacedOffsets,
                           std::vector<SpanRemap>& outRemaps)
{
    if (request.baseIndex == nullptr)
        return true;
    return request.baseIndex->streamTableSlots(
        0,
        [&](const IndexSlot& slot)
        {
            if (!isOffsetReplaced(replacedOffsets, {slot.packedSpan}))
                outRemaps.push_back({slot.packedSpan, 0});
            return true;
        });
}

bool collectCompactionLiveRemaps(const CompactionPhase1Request& request,
                                 const std::vector<std::uint64_t>& replacedOffsets,
                                 std::vector<SpanRemap>& outRemaps)
{
    if (!collectBaseLiveRemaps(request, replacedOffsets, outRemaps))
        return false;
    for (const auto& entry: request.primaryEntries)
    {
        if (entry.span)
            outRemaps.push_back({packRecordSpan(*entry.span), 0});
    }
    std::sort(outRemaps.begin(),
              outRemaps.end(),
              [](const SpanRemap& a, const SpanRemap& b)
              { return a.oldPackedSpan < b.oldPackedSpan; });
    return true;
}

bool copyLiveRecordsIntoCompactedLog(const LogFileReader& logReader,
                                     std::vector<SpanRemap>& remaps,
                                     CompactionLogWriteState& writeState)
{
    auto logBuffer = SequentialLogBuffer {logReader};
    auto framePayload = std::string {};
    auto batch = std::vector<CompactBatchRecord> {};
    batch.reserve(compactionFrameRecordLimit);

    for (auto remapIdx = std::size_t {0}; remapIdx < remaps.size(); ++remapIdx)
    {
        const auto oldSpan = unpackRecordSpan(remaps[remapIdx].oldPackedSpan);
        const auto raw = logBuffer.readSpan(oldSpan);
        const auto parsed = raw ? parseRecordLine({*raw}) : std::nullopt;
        if (!parsed || !parsed->isSet)
            return false;

        batch.push_back({remapIdx, framePayload.size(), oldSpan.byteLength});
        framePayload.append(*raw);
        if (batch.size() >= compactionFrameRecordLimit
            && !flushCompactionBatch(framePayload, batch, remaps, writeState))
        {
            return false;
        }
    }
    return flushCompactionBatch(framePayload, batch, remaps, writeState);
}

bool streamCompactedLogFile(const CompactionPhase1Request& request,
                            std::vector<SpanRemap>& remaps,
                            CompactionLogWriteState& writeState)
{
    writeState.output.open(eacp::toStdPath(request.tempLogPath),
                           std::ios::binary | std::ios::trunc);
    if (!writeState.output.is_open())
        return false;

    const auto headerLine = makeLogHeaderLineForGeneration(request.nextGeneration);
    writeState.output.write(headerLine.data(),
                            static_cast<std::streamsize>(headerLine.size()));
    writeState.bytesWritten = headerLine.size();
    if (!writeState.output)
        return false;

    if (!remaps.empty())
    {
        if (request.logReader == nullptr
            || !copyLiveRecordsIntoCompactedLog(
                *request.logReader, remaps, writeState))
        {
            return false;
        }
    }

    writeState.output.flush();
    const auto ok = static_cast<bool>(writeState.output);
    writeState.output.close();
    return ok && syncFileToDisk(request.tempLogPath);
}

IndexFinalizeRequest
    makeCompactedFinalizeRequest(const CompactionPhase1Request& request,
                                 const MergeStats& primaryStats,
                                 const CompactionLogWriteState& writeState)
{
    const auto tempLogStamp = stampFile(request.tempLogPath);
    auto out = IndexFinalizeRequest {};
    out.header.tableCount =
        static_cast<std::uint16_t>(1 + request.secondaryFieldCount);
    out.header.flags = 0u;
    out.header.generation = request.nextGeneration;
    out.header.indexedLogBytes = writeState.bytesWritten;
    out.header.liveRecordCount = primaryStats.slotCount;
    out.header.liveRecordBytes = primaryStats.byteSum;
    out.header.schemaHash = request.schemaHash;
    out.anchor.logFileId = tempLogStamp.fileId;
    out.anchor.logModifiedTicks = tempLogStamp.modifiedTicks;
    out.anchor.lastFrameOffset = writeState.lastFrameOffset;
    out.anchor.lastFrameCrc32 = writeState.lastFrameCrc32;
    return out;
}

bool writeCompactedIndexFile(const CompactionPhase1Request& request,
                             const std::vector<std::uint64_t>& replacedOffsets,
                             const std::vector<SpanRemap>& remaps,
                             const CompactionLogWriteState& writeState)
{
    const auto primaryBuild = buildSortedLivePrimarySlots(request.primaryEntries);
    auto writer = IndexFileWriter {request.tempIndexPath};
    if (!writer.isOpen())
        return false;

    auto primaryStats = MergeStats {};
    const auto primaryInput = TableMergeInput {
        request.baseIndex, 0, &replacedOffsets, &primaryBuild.slots, &remaps};
    if (!mergeTableIntoWriter(primaryInput, writer, primaryStats))
        return false;

    const auto secSpec = SecondaryTablesMergeSpec {
        request.baseIndex, &replacedOffsets, &request.secondaryEntries, &remaps};
    if (!mergeAllSecondaryTables(secSpec, writer))
        return false;

    return writer.finalizeAndSync(
        makeCompactedFinalizeRequest(request, primaryStats, writeState));
}

IndexFinalizeRequest makeDeltaFinalizeRequest(const DeltaMergeRequest& request,
                                              const MergeStats& primaryStats,
                                              bool hasDeadRecords)
{
    auto out = IndexFinalizeRequest {};
    out.header.tableCount =
        static_cast<std::uint16_t>(1 + request.secondaryFieldCount);
    out.header.flags = hasDeadRecords ? indexFlagHasDeadRecords : 0u;
    out.header.generation = request.generation;
    out.header.indexedLogBytes = request.indexedLogBytes;
    out.header.liveRecordCount = primaryStats.slotCount;
    out.header.liveRecordBytes = primaryStats.byteSum;
    out.header.schemaHash = request.schemaHash;
    out.anchor.logFileId = request.logStamp.fileId;
    out.anchor.logModifiedTicks = request.logStamp.modifiedTicks;
    out.anchor.lastFrameOffset = request.lastFrameOffset;
    out.anchor.lastFrameCrc32 = request.lastFrameCrc32;
    return out;
}
void cleanupTempPair(const eacp::FilePath& first, const eacp::FilePath& second)
{
    removeFileQuietly(first);
    removeFileQuietly(second);
}

CompactionPhase1Result makePhase1Success(const CompactionLogWriteState& writeState)
{
    auto result = CompactionPhase1Result {};
    result.succeeded = true;
    result.compactedLogBytes = writeState.bytesWritten;
    result.liveRecordCount = writeState.liveRecordCount;
    result.liveRecordBytes = writeState.liveRecordBytes;
    result.lastFrameOffset = writeState.lastFrameOffset;
    result.lastFrameCrc32 = writeState.lastFrameCrc32;
    return result;
}
} // namespace

bool mergeDeltaIntoIndex(const DeltaMergeRequest& request)
{
    const auto replacedOffsets = collectReplacedBaseOffsets(
        {request.baseIndex, request.logReader, &request.primaryEntries});
    if (!replacedOffsets)
        return false;

    const auto primaryBuild = buildSortedLivePrimarySlots(request.primaryEntries);
    auto writer = IndexFileWriter {request.tempIndexPath};
    if (!writer.isOpen())
        return false;

    auto primaryStats = MergeStats {};
    const auto primaryInput = TableMergeInput {
        request.baseIndex, 0, &*replacedOffsets, &primaryBuild.slots, nullptr};
    if (!mergeTableIntoWriter(primaryInput, writer, primaryStats))
        return false;

    const auto secSpec = SecondaryTablesMergeSpec {
        request.baseIndex, &*replacedOffsets, &request.secondaryEntries, nullptr};
    if (!mergeAllSecondaryTables(secSpec, writer))
        return false;

    const auto hasDeadRecords = request.hasDeadRecordsInPrefix
                                || primaryBuild.hadAnyRemove
                                || !replacedOffsets->empty();
    return writer.finalizeAndSync(
        makeDeltaFinalizeRequest(request, primaryStats, hasDeadRecords));
}

CompactionPhase1Result runCompactionPhase1(const CompactionPhase1Request& request)
{
    const auto replacedOffsets = collectReplacedBaseOffsets(
        {request.baseIndex, request.logReader, &request.primaryEntries});
    if (!replacedOffsets)
        return {};

    auto remaps = std::vector<SpanRemap> {};
    if (!collectCompactionLiveRemaps(request, *replacedOffsets, remaps))
        return {};

    auto writeState = CompactionLogWriteState {};
    if (!streamCompactedLogFile(request, remaps, writeState))
    {
        removeFileQuietly(request.tempLogPath);
        return {};
    }

    if (!writeCompactedIndexFile(request, *replacedOffsets, remaps, writeState))
    {
        cleanupTempPair(request.tempLogPath, request.tempIndexPath);
        return {};
    }
    return makePhase1Success(writeState);
}
} // namespace emberstore::detail
