#pragma once

#include "AtomicFile.h"
#include "LogFormat.h"

#include <cstddef>
#include <cstdint>
#include <fstream>
#include <functional>
#include <memory>
#include <optional>
#include <span>
#include <string>
#include <string_view>
#include <vector>

namespace emberstore::detail
{
inline constexpr auto indexHeaderMagic = std::string_view {"EMBIDX01"};
inline constexpr auto indexFooterMagic = std::string_view {"EMBIDXE1"};
inline constexpr auto indexFormatVersion = std::uint16_t {1};
inline constexpr auto indexHeaderBytes = std::size_t {72};
inline constexpr auto indexLogAnchorBytes = std::size_t {32};
inline constexpr auto indexTableDescriptorBytes = std::size_t {24};
inline constexpr auto indexFooterBytes = std::size_t {24};
inline constexpr auto indexBlockBytes = std::size_t {4096};
inline constexpr auto indexSlotBytes = std::size_t {16};
inline constexpr auto slotsPerIndexBlock = indexBlockBytes / indexSlotBytes;
inline constexpr auto indexFlagHasDeadRecords = std::uint32_t {1u};
inline constexpr auto maxTailReplayBytes = std::uint64_t {16} << 20;
inline constexpr auto maxUnindexedDeltaEntries = std::size_t {200'000};
inline constexpr auto partitionedRebuildByteThreshold = std::uint64_t {16} << 20;
inline constexpr auto indexPartitionCount = std::size_t {16};
inline constexpr auto indexPartitionShiftBits = 60u;

struct IndexSlot
{
    std::uint64_t hash = 0;
    std::uint64_t packedSpan = 0;

    bool operator==(const IndexSlot&) const = default;
};

inline bool isIndexSlotBefore(const IndexSlot& first, const IndexSlot& second)
{
    if (first.hash != second.hash)
        return first.hash < second.hash;
    return first.packedSpan < second.packedSpan;
}

struct IndexHeader
{
    std::uint16_t version = indexFormatVersion;
    std::uint16_t tableCount = 1;
    std::uint32_t flags = 0;
    std::int64_t generation = 0;
    std::uint64_t indexedLogBytes = 0;
    std::uint64_t liveRecordCount = 0;
    std::uint64_t liveRecordBytes = 0;
    std::uint64_t schemaHash = 0;
    std::uint64_t directoryOffset = 0;
};

struct LogAnchor
{
    std::uint64_t logFileId = 0;
    std::int64_t logModifiedTicks = 0;
    std::uint64_t lastFrameOffset = 0;
    std::uint32_t lastFrameCrc32 = 0;
};

struct IndexTableMeta
{
    std::uint64_t dataOffset = 0;
    std::uint64_t slotCount = 0;
    std::uint32_t blockCount = 0;
    std::vector<std::uint64_t> fenceFirstHashes;
    std::vector<std::uint32_t> blockCrc32s;
};

struct OpenIndexRequest
{
    eacp::FilePath indexPath;
    const LogFileReader* logReader = nullptr;
    FileStamp logStamp;
    std::int64_t expectedGeneration = 0;
    std::uint64_t expectedSchemaHash = 0;
    std::uint16_t expectedTableCount = 1;
    std::uint64_t logSize = 0;
};

struct IndexLookupQuery
{
    std::size_t tableIndex = 0;
    std::uint64_t targetHash = 0;
};

struct IndexLookupResult
{
    bool isIndexCorrupt = false;
    std::vector<RecordSpan> spans;
};

// Buffers sequential reads from a LogFileReader in 512 KB chunks so full scans,
// iteration, and compaction avoid millions of small pread syscalls.
class SequentialLogBuffer
{
public:
    explicit SequentialLogBuffer(const LogFileReader& readerToUse);

    std::optional<std::string_view> readSpan(const RecordSpan& span);

private:
    bool refillStartingAt(const RecordSpan& span);

    const LogFileReader& reader;
    std::vector<std::byte> chunk;
    std::uint64_t chunkStart = 0;
    std::size_t chunkFilled = 0;
    std::string largeRecordBuffer;
};

// In-memory handle to an open <name>.idx file. Keeps only the header, anchor,
// and per-block fence hashes and CRCs in RAM (~700 KB at 5M items across 3
// tables), reading 4 KB blocks on demand through one persistent file handle.
class LogIndex
{
private:
    struct ConstructTag
    {
    };

public:
    explicit LogIndex(ConstructTag) {}

    static std::shared_ptr<const LogIndex>
        openValidated(const OpenIndexRequest& request);

    const IndexHeader& getHeader() const { return header; }
    const LogAnchor& getAnchor() const { return anchor; }
    std::size_t getTableCount() const { return tables.size(); }

    bool hasDeadRecordsInIndexedPrefix() const
    {
        return (header.flags & indexFlagHasDeadRecords) != 0u;
    }

    IndexLookupResult findCandidateSpans(const IndexLookupQuery& query) const;

    bool streamTableSlots(std::size_t tableIndex,
                          const std::function<bool(const IndexSlot&)>& onSlot) const;

private:
    IndexHeader header;
    LogAnchor anchor;
    std::vector<IndexTableMeta> tables;
    std::shared_ptr<const LogFileReader> reader;
};

struct IndexFinalizeRequest
{
    IndexHeader header;
    LogAnchor anchor;
};

// Streams sorted IndexSlot tables directly to a temporary index file in 4 KB
// blocks, then writes the directory, footer, and back-patched header with CRCs.
class IndexFileWriter
{
public:
    explicit IndexFileWriter(eacp::FilePath tempPathToUse);
    ~IndexFileWriter();

    IndexFileWriter(const IndexFileWriter&) = delete;
    IndexFileWriter& operator=(const IndexFileWriter&) = delete;

    bool isOpen() const { return output.is_open(); }
    bool beginTable();
    bool appendSlot(const IndexSlot& slot);
    bool finishTable();
    bool finalizeAndSync(const IndexFinalizeRequest& request);

private:
    bool flushBlock();
    bool writeBytes(std::span<const std::byte> bytes);

    eacp::FilePath tempPath;
    std::ofstream output;
    std::uint64_t bytesWritten = 0;
    std::vector<IndexTableMeta> tables;
    IndexTableMeta currentTable;
    std::vector<std::byte> blockBuffer;
    std::size_t slotsInCurrentBlock = 0;
    bool isFinalized = false;
};

struct DeltaPrimaryEntry
{
    std::uint64_t keyHash = 0;
    std::string_view id;
    std::optional<RecordSpan> span;
};

struct DeltaSecondaryEntry
{
    std::uint64_t valueHash = 0;
    RecordSpan span;
};

using SecondaryEmitCallback =
    std::function<void(std::size_t fieldIndex, std::uint64_t valueHash)>;
using SecondaryExtractCallback = std::function<bool(
    std::string_view jsonText, const SecondaryEmitCallback& emit)>;
using RecordJsonValidator = std::function<bool(std::string_view jsonText)>;

struct RebuildIndexRequest
{
    const LogFileReader* logReader = nullptr;
    eacp::FilePath indexPath;
    FileStamp logStamp;
    std::int64_t generation = 0;
    std::uint64_t headerByteCount = 0;
    std::uint64_t logSize = 0;
    std::uint64_t schemaHash = 0;
    std::uint16_t secondaryFieldCount = 0;
    SecondaryExtractCallback extractSecondaryHashes;
    RecordJsonValidator validateRecordJson;
};

struct RebuildIndexResult
{
    bool succeeded = false;
    bool isCorrupt = false;
    std::string_view corruptionReason;
    std::uint64_t validEndOffset = 0;
    std::uint64_t appliedFrameCount = 0;
    std::uint64_t lastFrameOffset = 0;
    std::uint32_t lastFrameCrc32 = 0;
    std::shared_ptr<const LogIndex> openedIndex;
};

struct DeltaMergeRequest
{
    const LogFileReader* logReader = nullptr;
    const LogIndex* baseIndex = nullptr;
    eacp::FilePath tempIndexPath;
    FileStamp logStamp;
    std::int64_t generation = 0;
    std::uint64_t indexedLogBytes = 0;
    std::uint64_t lastFrameOffset = 0;
    std::uint32_t lastFrameCrc32 = 0;
    std::uint64_t schemaHash = 0;
    std::uint16_t secondaryFieldCount = 0;
    bool hasDeadRecordsInPrefix = false;
    std::vector<DeltaPrimaryEntry> primaryEntries;
    std::vector<std::vector<DeltaSecondaryEntry>> secondaryEntries;
};

struct CompactionPhase1Request
{
    const LogFileReader* logReader = nullptr;
    const LogIndex* baseIndex = nullptr;
    eacp::FilePath tempLogPath;
    eacp::FilePath tempIndexPath;
    std::int64_t nextGeneration = 1;
    std::uint64_t schemaHash = 0;
    std::uint16_t secondaryFieldCount = 0;
    std::vector<DeltaPrimaryEntry> primaryEntries;
    std::vector<std::vector<DeltaSecondaryEntry>> secondaryEntries;
};

struct CompactionPhase1Result
{
    bool succeeded = false;
    std::uint64_t compactedLogBytes = 0;
    std::uint64_t liveRecordCount = 0;
    std::uint64_t liveRecordBytes = 0;
    std::uint64_t lastFrameOffset = 0;
    std::uint32_t lastFrameCrc32 = 0;
};

RebuildIndexResult rebuildIndexFromLog(const RebuildIndexRequest& request);
bool mergeDeltaIntoIndex(const DeltaMergeRequest& request);
CompactionPhase1Result runCompactionPhase1(const CompactionPhase1Request& request);
} // namespace emberstore::detail
