#include "LogIndex.h"

#include <eacp/Core/Utils/StdPath.h>

#include <algorithm>
#include <array>
#include <cstring>
#include <filesystem>
#include <limits>
#include <system_error>

namespace emberstore::detail
{
namespace
{
namespace fs = std::filesystem;

constexpr auto bitsPerByte = 8u;
constexpr auto byteMask = std::uint64_t {0xFFu};
constexpr auto emptySpanMarker = std::uint64_t {0};
constexpr auto tombstoneSpanMarker = std::numeric_limits<std::uint64_t>::max();
constexpr auto initialTableCapacity = std::size_t {64};
constexpr auto maxLoadNumerator = std::size_t {13};
constexpr auto maxLoadDenominator = std::size_t {20};
constexpr auto primaryPartitionBufferBytes = std::size_t {64 * 1024};
constexpr auto secondaryPartitionBufferBytes = std::size_t {16 * 1024};
constexpr auto reservedZero32 = std::uint32_t {0};

struct LiveKeySlot
{
    Hash128 keyHash;
    std::uint64_t packedSpan = emptySpanMarker;
};

struct PartitionFileSpec
{
    eacp::FilePath path;
    std::size_t bufferBytes = primaryPartitionBufferBytes;
};

struct PartitionedBuildOutput
{
    std::uint64_t liveRecordCount = 0;
    std::uint64_t liveRecordBytes = 0;
    std::vector<std::uint64_t> livePackedSpans;
};

struct PrimarySlotEmitSpec
{
    const std::vector<IndexSlot>* slots = nullptr;
    bool keepSpansForPass2 = false;
};

void appendU16(std::vector<std::byte>& out, std::uint16_t value)
{
    for (auto byteIndex = std::size_t {0}; byteIndex < sizeof(value); ++byteIndex)
    {
        const auto shifted = (value >> (byteIndex * bitsPerByte)) & byteMask;
        out.push_back(static_cast<std::byte>(shifted));
    }
}

void appendU32(std::vector<std::byte>& out, std::uint32_t value)
{
    for (auto byteIndex = std::size_t {0}; byteIndex < sizeof(value); ++byteIndex)
    {
        const auto shifted = (value >> (byteIndex * bitsPerByte)) & byteMask;
        out.push_back(static_cast<std::byte>(shifted));
    }
}

void appendU64(std::vector<std::byte>& out, std::uint64_t value)
{
    for (auto byteIndex = std::size_t {0}; byteIndex < sizeof(value); ++byteIndex)
    {
        const auto shifted = (value >> (byteIndex * bitsPerByte)) & byteMask;
        out.push_back(static_cast<std::byte>(shifted));
    }
}

void appendTextBytes(std::vector<std::byte>& out, const ByteText& text)
{
    for (const auto ch: text.text)
        out.push_back(static_cast<std::byte>(static_cast<unsigned char>(ch)));
}

void removeFileQuietly(const eacp::FilePath& path)
{
    auto ignored = std::error_code {};
    fs::remove(eacp::toStdPath(path), ignored);
}

std::vector<std::byte> encodeIndexHeader(const IndexHeader& header)
{
    auto bytes = std::vector<std::byte> {};
    bytes.reserve(indexHeaderBytes);
    appendTextBytes(bytes, {indexHeaderMagic});
    appendU16(bytes, header.version);
    appendU16(bytes, header.tableCount);
    appendU32(bytes, header.flags);
    appendU64(bytes, static_cast<std::uint64_t>(header.generation));
    appendU64(bytes, header.indexedLogBytes);
    appendU64(bytes, header.liveRecordCount);
    appendU64(bytes, header.liveRecordBytes);
    appendU64(bytes, header.schemaHash);
    appendU64(bytes, header.directoryOffset);
    appendU32(bytes, computeCrc32(bytes));
    appendU32(bytes, reservedZero32);
    return bytes;
}

std::vector<std::byte> encodeDirectory(const LogAnchor& anchor,
                                       const std::vector<IndexTableMeta>& tables)
{
    auto bytes = std::vector<std::byte> {};
    appendU64(bytes, anchor.logFileId);
    appendU64(bytes, static_cast<std::uint64_t>(anchor.logModifiedTicks));
    appendU64(bytes, anchor.lastFrameOffset);
    appendU32(bytes, anchor.lastFrameCrc32);
    appendU32(bytes, reservedZero32);

    for (const auto& table: tables)
    {
        appendU64(bytes, table.dataOffset);
        appendU64(bytes, table.slotCount);
        appendU32(bytes, table.blockCount);
        appendU32(bytes, reservedZero32);
        for (const auto hash: table.fenceFirstHashes)
            appendU64(bytes, hash);
        for (const auto crc: table.blockCrc32s)
            appendU32(bytes, crc);
    }
    return bytes;
}

std::vector<std::byte> encodeFooter(std::span<const std::byte> directoryBytes,
                                    std::uint64_t expectedFileSize)
{
    auto bytes = std::vector<std::byte> {};
    bytes.reserve(indexFooterBytes);
    appendU64(bytes, expectedFileSize);
    auto crc = computeCrc32(directoryBytes);
    crc = advanceCrc32({crc}, bytes);
    appendU32(bytes, crc);
    appendU32(bytes, reservedZero32);
    appendTextBytes(bytes, {indexFooterMagic});
    return bytes;
}

// Open-addressed hash table keyed by 128-bit record key hash for deduplicating
// log keys in bounded memory (24 bytes per slot, no key strings stored).
class LiveSpanTable
{
public:
    LiveSpanTable()
        : slots(initialTableCapacity)
    {
    }

    void apply(const LiveKeySlot& entry)
    {
        if (entry.packedSpan == tombstoneSpanMarker)
            eraseKey(entry.keyHash);
        else
            upsertKey(entry);
    }

    void extractSortedSlots(std::vector<IndexSlot>& outSlots) const
    {
        outSlots.clear();
        outSlots.reserve(liveCount);
        for (const auto& slot: slots)
        {
            if (isOccupied(slot))
                outSlots.push_back({slot.keyHash.low, slot.packedSpan});
        }
        std::sort(outSlots.begin(), outSlots.end(), isIndexSlotBefore);
    }

private:
    static bool isOccupied(const LiveKeySlot& slot)
    {
        return slot.packedSpan != emptySpanMarker
               && slot.packedSpan != tombstoneSpanMarker;
    }

    std::size_t findInsertSlot(const Hash128& keyHash, bool& outFoundExisting) const
    {
        const auto mask = slots.size() - 1;
        auto index = static_cast<std::size_t>(keyHash.low) & mask;
        auto firstTombstone = slots.size();
        for (;;)
        {
            const auto& current = slots[index];
            if (current.packedSpan == emptySpanMarker)
            {
                outFoundExisting = false;
                return firstTombstone < slots.size() ? firstTombstone : index;
            }
            if (current.packedSpan == tombstoneSpanMarker)
            {
                if (firstTombstone == slots.size())
                    firstTombstone = index;
            }
            else if (current.keyHash == keyHash)
            {
                outFoundExisting = true;
                return index;
            }
            index = (index + 1) & mask;
        }
    }

    void upsertKey(const LiveKeySlot& entry)
    {
        if ((usedCount + 1) * maxLoadDenominator >= slots.size() * maxLoadNumerator)
            rehashTo(slots.size() * 2);

        auto foundExisting = false;
        const auto target = findInsertSlot(entry.keyHash, foundExisting);
        if (foundExisting)
        {
            slots[target].packedSpan = entry.packedSpan;
            return;
        }
        if (slots[target].packedSpan == emptySpanMarker)
            ++usedCount;
        slots[target] = entry;
        ++liveCount;
    }

    void eraseKey(const Hash128& keyHash)
    {
        const auto mask = slots.size() - 1;
        auto index = static_cast<std::size_t>(keyHash.low) & mask;
        for (;;)
        {
            auto& current = slots[index];
            if (current.packedSpan == emptySpanMarker)
                return;
            if (isOccupied(current) && current.keyHash == keyHash)
            {
                current.packedSpan = tombstoneSpanMarker;
                --liveCount;
                return;
            }
            index = (index + 1) & mask;
        }
    }

    void rehashTo(std::size_t newCapacity)
    {
        auto oldSlots = std::move(slots);
        slots.assign(newCapacity, LiveKeySlot {});
        liveCount = 0;
        usedCount = 0;
        for (const auto& entry: oldSlots)
        {
            if (isOccupied(entry))
                upsertKey(entry);
        }
    }

    std::vector<LiveKeySlot> slots;
    std::size_t liveCount = 0;
    std::size_t usedCount = 0;
};

template <typename Item>
class PartitionSpillFile
{
public:
    explicit PartitionSpillFile(const PartitionFileSpec& spec)
        : filePath(spec.path)
        , bufferLimit(spec.bufferBytes / sizeof(Item))
    {
        buffer.reserve(bufferLimit);
    }

    ~PartitionSpillFile() { cleanup(); }

    PartitionSpillFile(const PartitionSpillFile&) = delete;
    PartitionSpillFile& operator=(const PartitionSpillFile&) = delete;
    PartitionSpillFile(PartitionSpillFile&&) noexcept = default;
    PartitionSpillFile& operator=(PartitionSpillFile&&) noexcept = default;

    bool append(const Item& item)
    {
        buffer.push_back(item);
        if (buffer.size() >= bufferLimit)
            return flushBuffer();
        return true;
    }

    bool finishWriting()
    {
        if (!flushBuffer())
            return false;
        if (output.is_open())
            output.close();
        return !output.fail();
    }

    bool readAllInto(std::vector<Item>& outItems)
    {
        outItems.clear();
        if (!hasFile)
        {
            outItems = std::move(buffer);
            buffer.clear();
            return true;
        }
        auto input = std::ifstream {eacp::toStdPath(filePath), std::ios::binary};
        if (!input.is_open())
            return false;
        input.seekg(0, std::ios::end);
        const auto byteSize = static_cast<std::size_t>(input.tellg());
        input.seekg(0, std::ios::beg);
        outItems.resize(byteSize / sizeof(Item));
        if (byteSize > 0)
        {
            input.read(reinterpret_cast<char*>(outItems.data()),
                       static_cast<std::streamsize>(byteSize));
        }
        const auto ok = !input.fail();
        input.close();
        cleanup();
        return ok;
    }

    void cleanup()
    {
        if (output.is_open())
            output.close();
        if (hasFile)
        {
            removeFileQuietly(filePath);
            hasFile = false;
        }
        buffer.clear();
    }

private:
    bool flushBuffer()
    {
        if (buffer.empty())
            return true;
        if (!output.is_open())
        {
            output.open(eacp::toStdPath(filePath),
                        std::ios::binary | std::ios::trunc);
            if (!output.is_open())
                return false;
            hasFile = true;
        }
        const auto byteCount = buffer.size() * sizeof(Item);
        output.write(reinterpret_cast<const char*>(buffer.data()),
                     static_cast<std::streamsize>(byteCount));
        buffer.clear();
        return static_cast<bool>(output);
    }

    eacp::FilePath filePath;
    std::size_t bufferLimit = 1;
    std::vector<Item> buffer;
    std::ofstream output;
    bool hasFile = false;
};

struct Pass1ScanState
{
    bool usePartitions = false;
    LiveSpanTable inMemoryTable;
    std::vector<PartitionSpillFile<LiveKeySlot>> partitions;
    std::uint64_t validEndOffset = 0;
    std::uint64_t appliedFrameCount = 0;
    std::uint64_t totalRecordCount = 0;
    std::uint64_t lastFrameOffset = 0;
    std::uint32_t lastFrameCrc32 = 0;
    bool isCorrupt = false;
    std::string_view corruptionReason;
};

void initPass1Partitions(const RebuildIndexRequest& request, Pass1ScanState& state)
{
    if (!state.usePartitions)
        return;
    state.partitions.reserve(indexPartitionCount);
    for (auto partIdx = std::size_t {0}; partIdx < indexPartitionCount; ++partIdx)
    {
        const auto tag = "p" + std::to_string(partIdx);
        const auto path = makeUniqueTempPath({request.indexPath, tag});
        state.partitions.emplace_back(
            PartitionFileSpec {path, primaryPartitionBufferBytes});
    }
}

bool validateFrameRecordsJson(const RebuildIndexRequest& request,
                              const std::vector<ParsedRecord>& records)
{
    if (!request.validateRecordJson)
        return true;
    for (const auto& record: records)
    {
        if (record.isSet && !request.validateRecordJson(record.json))
            return false;
    }
    return true;
}

bool applyScannedFrameToPass1(const ScannedFrame& frame,
                              const std::vector<ParsedRecord>& records,
                              Pass1ScanState& state)
{
    for (const auto& record: records)
    {
        const auto keyHash = computeHash128({record.id});
        const auto recordSpan = RecordSpan {
            frame.payloadOffset + record.offsetInPayload, record.byteLength};
        const auto packed =
            record.isSet ? packRecordSpan(recordSpan) : tombstoneSpanMarker;
        const auto entry = LiveKeySlot {keyHash, packed};
        if (state.usePartitions)
        {
            const auto partIdx =
                static_cast<std::size_t>(keyHash.low >> indexPartitionShiftBits);
            if (!state.partitions[partIdx].append(entry))
                return false;
        }
        else
        {
            state.inMemoryTable.apply(entry);
        }
    }
    state.validEndOffset = frame.frameOffset + frame.frameByteCount;
    ++state.appliedFrameCount;
    state.totalRecordCount += records.size();
    state.lastFrameOffset = frame.frameOffset;
    state.lastFrameCrc32 = frame.header.crc32;
    return true;
}

enum class FrameStepStatus
{
    Applied,
    ReachedEnd,
    Failed,
};

FrameStepStatus processOnePass1Frame(const RebuildIndexRequest& request,
                                     std::vector<ParsedRecord>& records,
                                     Pass1ScanState& state)
{
    const auto frame =
        scanNextFrame(*request.logReader, {state.validEndOffset, request.logSize});
    if (frame.status == FrameScanStatus::EndOfFile
        || frame.status == FrameScanStatus::TornTail)
    {
        return FrameStepStatus::ReachedEnd;
    }
    if (frame.status == FrameScanStatus::Corrupt)
    {
        state.isCorrupt = true;
        state.corruptionReason = frame.corruptionReason;
        return FrameStepStatus::Failed;
    }

    const auto payloadSlice =
        FramePayloadSlice {frame.payload, frame.header.recordCount};
    if (!parseAllFrameRecords(payloadSlice, records))
    {
        state.isCorrupt = true;
        state.corruptionReason = "record inside valid frame failed verification";
        return FrameStepStatus::Failed;
    }
    if (!state.usePartitions && !validateFrameRecordsJson(request, records))
    {
        state.isCorrupt = true;
        state.corruptionReason = "record JSON failed schema or syntax validation";
        return FrameStepStatus::Failed;
    }
    if (!applyScannedFrameToPass1(frame, records, state))
        return FrameStepStatus::Failed;
    return FrameStepStatus::Applied;
}

bool finishPass1Partitions(Pass1ScanState& state)
{
    for (auto& part: state.partitions)
    {
        if (!part.finishWriting())
            return false;
    }
    return true;
}

bool runPass1LogScan(const RebuildIndexRequest& request, Pass1ScanState& state)
{
    state.validEndOffset = request.headerByteCount;
    initPass1Partitions(request, state);

    auto records = std::vector<ParsedRecord> {};
    for (;;)
    {
        const auto step = processOnePass1Frame(request, records, state);
        if (step == FrameStepStatus::ReachedEnd)
            break;
        if (step == FrameStepStatus::Failed)
            return false;
    }
    return finishPass1Partitions(state);
}

bool emitSortedSlotsToTable0(const PrimarySlotEmitSpec& spec,
                             IndexFileWriter& writer,
                             PartitionedBuildOutput& output)
{
    for (const auto& slot: *spec.slots)
    {
        if (!writer.appendSlot(slot))
            return false;
        ++output.liveRecordCount;
        output.liveRecordBytes += unpackRecordSpan(slot.packedSpan).byteLength;
        if (spec.keepSpansForPass2)
            output.livePackedSpans.push_back(slot.packedSpan);
    }
    return true;
}

bool emitPartitionedPrimaryTable(bool keepSpans,
                                 Pass1ScanState& state,
                                 IndexFileWriter& writer,
                                 PartitionedBuildOutput& output)
{
    auto sortedSlots = std::vector<IndexSlot> {};
    auto partitionItems = std::vector<LiveKeySlot> {};
    for (auto& part: state.partitions)
    {
        if (!part.readAllInto(partitionItems))
            return false;
        auto table = LiveSpanTable {};
        for (const auto& item: partitionItems)
            table.apply(item);
        partitionItems.clear();
        table.extractSortedSlots(sortedSlots);
        if (!emitSortedSlotsToTable0({&sortedSlots, keepSpans}, writer, output))
            return false;
    }
    return true;
}

bool writePrimaryTableFromPass1(const RebuildIndexRequest& request,
                                Pass1ScanState& state,
                                IndexFileWriter& writer,
                                PartitionedBuildOutput& output)
{
    if (!writer.beginTable())
        return false;

    const auto keepSpans = request.secondaryFieldCount > 0;
    if (!state.usePartitions)
    {
        auto sortedSlots = std::vector<IndexSlot> {};
        state.inMemoryTable.extractSortedSlots(sortedSlots);
        if (!emitSortedSlotsToTable0({&sortedSlots, keepSpans}, writer, output))
            return false;
        return writer.finishTable();
    }

    if (!emitPartitionedPrimaryTable(keepSpans, state, writer, output))
        return false;
    return writer.finishTable();
}

struct SecondarySpillState
{
    bool usePartitions = false;
    std::vector<std::vector<IndexSlot>> inMemoryByField;
    std::vector<std::vector<PartitionSpillFile<IndexSlot>>> partitionsByField;
};

void initSecondarySpillState(const RebuildIndexRequest& request,
                             bool usePartitions,
                             SecondarySpillState& state)
{
    state.usePartitions = usePartitions;
    const auto fieldCount = std::size_t {request.secondaryFieldCount};
    if (!usePartitions)
    {
        state.inMemoryByField.resize(fieldCount);
        return;
    }

    state.partitionsByField.resize(fieldCount);
    for (auto fieldIdx = std::size_t {0}; fieldIdx < fieldCount; ++fieldIdx)
    {
        state.partitionsByField[fieldIdx].reserve(indexPartitionCount);
        for (auto partIdx = std::size_t {0}; partIdx < indexPartitionCount;
             ++partIdx)
        {
            const auto tag =
                "s" + std::to_string(fieldIdx) + "_" + std::to_string(partIdx);
            const auto path = makeUniqueTempPath({request.indexPath, tag});
            state.partitionsByField[fieldIdx].emplace_back(
                PartitionFileSpec {path, secondaryPartitionBufferBytes});
        }
    }
}

bool appendSecondarySpillSlot(SecondarySpillState& state,
                              std::size_t fieldIndex,
                              const IndexSlot& slot)
{
    if (!state.usePartitions)
    {
        state.inMemoryByField[fieldIndex].push_back(slot);
        return true;
    }
    const auto partIdx =
        static_cast<std::size_t>(slot.hash >> indexPartitionShiftBits);
    return state.partitionsByField[fieldIndex][partIdx].append(slot);
}

struct SecondaryExtractContext
{
    const RebuildIndexRequest* request = nullptr;
    SequentialLogBuffer* logBuffer = nullptr;
    SecondarySpillState* spillState = nullptr;
    RebuildIndexResult* result = nullptr;
};

bool extractSecondaryForOneRecord(const SecondaryExtractContext& context,
                                  std::uint64_t packedSpan)
{
    const auto raw = context.logBuffer->readSpan(unpackRecordSpan(packedSpan));
    const auto parsed = raw ? parseRecordLine({*raw}) : std::nullopt;
    if (!parsed || !parsed->isSet)
    {
        context.result->isCorrupt = true;
        context.result->corruptionReason =
            "live record failed verification in pass 2";
        return false;
    }
    auto ioFailed = false;
    const auto extracted = context.request->extractSecondaryHashes(
        parsed->json,
        [&](std::size_t fieldIndex, std::uint64_t valueHash)
        {
            if (!appendSecondarySpillSlot(
                    *context.spillState, fieldIndex, {valueHash, packedSpan}))
            {
                ioFailed = true;
            }
        });
    if (!extracted)
    {
        context.result->isCorrupt = true;
        context.result->corruptionReason = "record JSON failed extraction in pass 2";
        return false;
    }
    return !ioFailed;
}

bool finishSecondaryPartitions(SecondarySpillState& spillState)
{
    for (auto& fieldParts: spillState.partitionsByField)
    {
        for (auto& part: fieldParts)
        {
            if (!part.finishWriting())
                return false;
        }
    }
    return true;
}

bool collectSecondarySlotsPass2(const RebuildIndexRequest& request,
                                std::vector<std::uint64_t>& livePackedSpans,
                                SecondarySpillState& spillState,
                                RebuildIndexResult& result)
{
    std::sort(livePackedSpans.begin(), livePackedSpans.end());
    auto logBuffer = SequentialLogBuffer {*request.logReader};
    const auto context =
        SecondaryExtractContext {&request, &logBuffer, &spillState, &result};
    for (const auto packedSpan: livePackedSpans)
    {
        if (!extractSecondaryForOneRecord(context, packedSpan))
            return false;
    }
    std::vector<std::uint64_t> {}.swap(livePackedSpans);
    return finishSecondaryPartitions(spillState);
}

bool appendSortedSlotSlice(std::vector<IndexSlot>& slots, IndexFileWriter& writer)
{
    std::sort(slots.begin(), slots.end(), isIndexSlotBefore);
    for (const auto& slot: slots)
    {
        if (!writer.appendSlot(slot))
            return false;
    }
    return true;
}

bool writePartitionedSecondaryTable(
    std::vector<PartitionSpillFile<IndexSlot>>& parts, IndexFileWriter& writer)
{
    auto scratch = std::vector<IndexSlot> {};
    for (auto& part: parts)
    {
        if (!part.readAllInto(scratch) || !appendSortedSlotSlice(scratch, writer))
            return false;
    }
    return true;
}

bool writeOneSecondaryTable(SecondarySpillState& spillState,
                            std::size_t fieldIdx,
                            IndexFileWriter& writer)
{
    if (!writer.beginTable())
        return false;

    if (!spillState.usePartitions)
    {
        auto& slots = spillState.inMemoryByField[fieldIdx];
        if (!appendSortedSlotSlice(slots, writer))
            return false;
        slots.clear();
        return writer.finishTable();
    }

    if (!writePartitionedSecondaryTable(spillState.partitionsByField[fieldIdx],
                                        writer))
    {
        return false;
    }
    return writer.finishTable();
}

bool writeSecondaryTablesFromSpill(SecondarySpillState& spillState,
                                   IndexFileWriter& writer)
{
    const auto fieldCount = spillState.usePartitions
                                ? spillState.partitionsByField.size()
                                : spillState.inMemoryByField.size();
    for (auto fieldIdx = std::size_t {0}; fieldIdx < fieldCount; ++fieldIdx)
    {
        if (!writeOneSecondaryTable(spillState, fieldIdx, writer))
            return false;
    }
    return true;
}

struct RebuiltIndexFinishContext
{
    const RebuildIndexRequest* request = nullptr;
    const Pass1ScanState* pass1 = nullptr;
    const PartitionedBuildOutput* primaryOut = nullptr;
    eacp::FilePath tempIndexPath;
};

bool finalizeRebuiltIndex(const RebuiltIndexFinishContext& context,
                          IndexFileWriter& writer)
{
    const auto& request = *context.request;
    auto header = IndexHeader {};
    header.tableCount = static_cast<std::uint16_t>(1 + request.secondaryFieldCount);
    header.flags =
        context.pass1->totalRecordCount > context.primaryOut->liveRecordCount
            ? indexFlagHasDeadRecords
            : 0u;
    header.generation = request.generation;
    header.indexedLogBytes = context.pass1->validEndOffset;
    header.liveRecordCount = context.primaryOut->liveRecordCount;
    header.liveRecordBytes = context.primaryOut->liveRecordBytes;
    header.schemaHash = request.schemaHash;

    auto anchor = LogAnchor {};
    anchor.logFileId = request.logStamp.fileId;
    anchor.logModifiedTicks = request.logStamp.modifiedTicks;
    anchor.lastFrameOffset = context.pass1->lastFrameOffset;
    anchor.lastFrameCrc32 = context.pass1->lastFrameCrc32;

    if (!writer.finalizeAndSync({header, anchor}))
        return false;

    const auto replaceErr = replaceFile(context.tempIndexPath, request.indexPath);
    if (replaceErr)
    {
        removeFileQuietly(context.tempIndexPath);
        return false;
    }
    const auto parent = request.indexPath.parentDirectory();
    if (!parent.empty())
        syncDirectoryToDisk(parent);
    return true;
}

struct SecondaryBuildContext
{
    const RebuildIndexRequest* request = nullptr;
    const Pass1ScanState* pass1 = nullptr;
    PartitionedBuildOutput* primaryOut = nullptr;
    RebuildIndexResult* result = nullptr;
};

bool writeSecondaryTablesIfRequested(const SecondaryBuildContext& context,
                                     IndexFileWriter& writer)
{
    if (context.request->secondaryFieldCount == 0)
        return true;
    auto spillState = SecondarySpillState {};
    initSecondarySpillState(
        *context.request, context.pass1->usePartitions, spillState);
    if (!collectSecondarySlotsPass2(*context.request,
                                    context.primaryOut->livePackedSpans,
                                    spillState,
                                    *context.result))
    {
        return false;
    }
    return writeSecondaryTablesFromSpill(spillState, writer);
}

OpenIndexRequest makeOpenRequestAfterRebuild(const RebuildIndexRequest& request,
                                             const Pass1ScanState& pass1)
{
    auto openReq = OpenIndexRequest {};
    openReq.indexPath = request.indexPath;
    openReq.logReader = request.logReader;
    openReq.logStamp = request.logStamp;
    openReq.expectedGeneration = request.generation;
    openReq.expectedSchemaHash = request.schemaHash;
    openReq.expectedTableCount =
        static_cast<std::uint16_t>(1 + request.secondaryFieldCount);
    openReq.logSize = pass1.validEndOffset;
    return openReq;
}
} // namespace

IndexFileWriter::IndexFileWriter(eacp::FilePath tempPathToUse)
    : tempPath(std::move(tempPathToUse))
{
    blockBuffer.reserve(indexBlockBytes);
    output.open(eacp::toStdPath(tempPath), std::ios::binary | std::ios::trunc);
    if (!output.is_open())
        return;

    auto placeholder = std::array<std::byte, indexHeaderBytes> {};
    if (!writeBytes(placeholder))
        output.close();
}

IndexFileWriter::~IndexFileWriter()
{
    if (output.is_open())
        output.close();
    if (!isFinalized)
        removeFileQuietly(tempPath);
}

bool IndexFileWriter::beginTable()
{
    currentTable = IndexTableMeta {};
    currentTable.dataOffset = bytesWritten;
    blockBuffer.clear();
    slotsInCurrentBlock = 0;
    return isOpen();
}

bool IndexFileWriter::appendSlot(const IndexSlot& slot)
{
    if (slotsInCurrentBlock == 0)
        currentTable.fenceFirstHashes.push_back(slot.hash);
    appendU64(blockBuffer, slot.hash);
    appendU64(blockBuffer, slot.packedSpan);
    ++slotsInCurrentBlock;
    ++currentTable.slotCount;
    if (slotsInCurrentBlock == slotsPerIndexBlock)
        return flushBlock();
    return true;
}

bool IndexFileWriter::finishTable()
{
    if (!flushBlock())
        return false;
    tables.push_back(std::move(currentTable));
    return true;
}

bool IndexFileWriter::flushBlock()
{
    if (slotsInCurrentBlock == 0)
        return true;
    currentTable.blockCrc32s.push_back(computeCrc32(blockBuffer));
    ++currentTable.blockCount;
    const auto written = writeBytes(blockBuffer);
    blockBuffer.clear();
    slotsInCurrentBlock = 0;
    return written;
}

bool IndexFileWriter::writeBytes(std::span<const std::byte> bytes)
{
    if (bytes.empty())
        return true;
    output.write(reinterpret_cast<const char*>(bytes.data()),
                 static_cast<std::streamsize>(bytes.size()));
    bytesWritten += bytes.size();
    return static_cast<bool>(output);
}

bool IndexFileWriter::finalizeAndSync(const IndexFinalizeRequest& request)
{
    auto header = request.header;
    header.version = indexFormatVersion;
    header.tableCount = static_cast<std::uint16_t>(tables.size());
    header.directoryOffset = bytesWritten;

    const auto directoryBytes = encodeDirectory(request.anchor, tables);
    const auto expectedFileSize =
        bytesWritten + directoryBytes.size() + indexFooterBytes;
    const auto footerBytes = encodeFooter(directoryBytes, expectedFileSize);
    if (!writeBytes(directoryBytes) || !writeBytes(footerBytes))
        return false;

    const auto headerBytes = encodeIndexHeader(header);
    output.seekp(0, std::ios::beg);
    output.write(reinterpret_cast<const char*>(headerBytes.data()),
                 static_cast<std::streamsize>(headerBytes.size()));
    output.flush();
    const auto streamOk = static_cast<bool>(output);
    output.close();
    if (!streamOk || !syncFileToDisk(tempPath))
        return false;

    isFinalized = true;
    return true;
}

RebuildIndexResult rebuildIndexFromLog(const RebuildIndexRequest& request)
{
    auto result = RebuildIndexResult {};
    if (request.logReader == nullptr)
        return result;

    auto pass1 = Pass1ScanState {};
    pass1.usePartitions = request.logSize > partitionedRebuildByteThreshold;
    if (!runPass1LogScan(request, pass1))
    {
        result.isCorrupt = pass1.isCorrupt;
        result.corruptionReason = pass1.corruptionReason;
        result.validEndOffset = pass1.validEndOffset;
        result.appliedFrameCount = pass1.appliedFrameCount;
        return result;
    }

    const auto tempIndexPath = makeUniqueTempPath({request.indexPath, "build"});
    auto writer = IndexFileWriter {tempIndexPath};
    auto primaryOut = PartitionedBuildOutput {};
    const auto wrotePrimary =
        writer.isOpen()
        && writePrimaryTableFromPass1(request, pass1, writer, primaryOut);
    if (!wrotePrimary)
        return result;

    const auto secondaryContext =
        SecondaryBuildContext {&request, &pass1, &primaryOut, &result};
    if (!writeSecondaryTablesIfRequested(secondaryContext, writer))
        return result;

    const auto finishContext =
        RebuiltIndexFinishContext {&request, &pass1, &primaryOut, tempIndexPath};
    if (!finalizeRebuiltIndex(finishContext, writer))
        return result;

    result.openedIndex =
        LogIndex::openValidated(makeOpenRequestAfterRebuild(request, pass1));
    result.succeeded = result.openedIndex != nullptr;
    result.validEndOffset = pass1.validEndOffset;
    result.appliedFrameCount = pass1.appliedFrameCount;
    result.lastFrameOffset = pass1.lastFrameOffset;
    result.lastFrameCrc32 = pass1.lastFrameCrc32;
    return result;
}
} // namespace emberstore::detail
