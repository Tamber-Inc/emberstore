#include "LogIndex.h"

#include <algorithm>
#include <array>
#include <cstring>

namespace emberstore::detail
{
namespace
{
constexpr auto bitsPerByte = 8u;
constexpr auto headerCrcOffset = std::size_t {64};
constexpr auto footerCrcCoveredBytes = std::size_t {8};
constexpr auto slotBatchReadCount = std::size_t {16};
constexpr auto framePrefixByte = std::byte {'@'};

struct ByteCursor
{
    std::span<const std::byte> data;
    std::size_t position = 0;

    bool hasRemaining(std::size_t count) const
    {
        return count <= data.size() && position <= data.size() - count;
    }

    std::uint16_t readU16()
    {
        auto value = std::uint16_t {0};
        for (auto byteIndex = std::size_t {0}; byteIndex < sizeof(value);
             ++byteIndex)
        {
            const auto b = std::to_integer<std::uint16_t>(data[position++]);
            value |= static_cast<std::uint16_t>(b << (byteIndex * bitsPerByte));
        }
        return value;
    }

    std::uint32_t readU32()
    {
        auto value = std::uint32_t {0};
        for (auto byteIndex = std::size_t {0}; byteIndex < sizeof(value);
             ++byteIndex)
        {
            const auto b = std::to_integer<std::uint32_t>(data[position++]);
            value |= b << (byteIndex * bitsPerByte);
        }
        return value;
    }

    std::uint64_t readU64()
    {
        auto value = std::uint64_t {0};
        for (auto byteIndex = std::size_t {0}; byteIndex < sizeof(value);
             ++byteIndex)
        {
            const auto b = std::to_integer<std::uint64_t>(data[position++]);
            value |= b << (byteIndex * bitsPerByte);
        }
        return value;
    }

    bool matchesText(const ByteText& expected)
    {
        if (!hasRemaining(expected.text.size()))
            return false;
        const auto equal = std::memcmp(data.data() + position,
                                       expected.text.data(),
                                       expected.text.size())
                           == 0;
        position += expected.text.size();
        return equal;
    }
};

struct BlockRange
{
    std::size_t startBlock = 0;
    std::size_t endBlock = 0;
};

struct BlockDecodeContext
{
    const IndexTableMeta* table = nullptr;
    std::size_t blockIndex = 0;
    std::span<const std::byte> bytes;
};

struct DecodedDirectory
{
    LogAnchor anchor;
    std::vector<IndexTableMeta> tables;
};

struct DirectoryReadRequest
{
    const LogFileReader* reader = nullptr;
    const IndexHeader* header = nullptr;
    std::uint64_t fileSize = 0;
};

struct BatchStreamStep
{
    const IndexTableMeta* table = nullptr;
    std::size_t startBlock = 0;
    std::size_t blockCount = 0;
};

std::size_t getSlotCountInBlock(const BlockDecodeContext& context)
{
    const auto firstSlot = std::uint64_t {context.blockIndex} * slotsPerIndexBlock;
    const auto remaining = context.table->slotCount - firstSlot;
    return static_cast<std::size_t>(
        std::min<std::uint64_t>(remaining, slotsPerIndexBlock));
}

bool decodeIndexHeader(std::span<const std::byte> bytes, IndexHeader& outHeader)
{
    if (bytes.size() != indexHeaderBytes)
        return false;
    auto cursor = ByteCursor {bytes};
    if (!cursor.matchesText({indexHeaderMagic}))
        return false;

    outHeader.version = cursor.readU16();
    outHeader.tableCount = cursor.readU16();
    outHeader.flags = cursor.readU32();
    outHeader.generation = static_cast<std::int64_t>(cursor.readU64());
    outHeader.indexedLogBytes = cursor.readU64();
    outHeader.liveRecordCount = cursor.readU64();
    outHeader.liveRecordBytes = cursor.readU64();
    outHeader.schemaHash = cursor.readU64();
    outHeader.directoryOffset = cursor.readU64();
    const auto storedCrc = cursor.readU32();
    const auto computedCrc = computeCrc32(bytes.subspan(0, headerCrcOffset));
    return storedCrc == computedCrc && outHeader.version == indexFormatVersion;
}

bool parseOneTableDescriptor(ByteCursor& cursor, IndexTableMeta& outMeta)
{
    if (!cursor.hasRemaining(indexTableDescriptorBytes))
        return false;
    outMeta.dataOffset = cursor.readU64();
    outMeta.slotCount = cursor.readU64();
    outMeta.blockCount = cursor.readU32();
    cursor.readU32();

    const auto fenceBytes = std::size_t {outMeta.blockCount} * sizeof(std::uint64_t);
    const auto crcBytes = std::size_t {outMeta.blockCount} * sizeof(std::uint32_t);
    if (!cursor.hasRemaining(fenceBytes + crcBytes))
        return false;

    outMeta.fenceFirstHashes.resize(outMeta.blockCount);
    for (auto& hash: outMeta.fenceFirstHashes)
        hash = cursor.readU64();
    outMeta.blockCrc32s.resize(outMeta.blockCount);
    for (auto& crc: outMeta.blockCrc32s)
        crc = cursor.readU32();
    return true;
}

bool parseDirectoryTables(ByteCursor& cursor,
                          const IndexHeader& header,
                          std::vector<IndexTableMeta>& outTables)
{
    outTables.clear();
    outTables.reserve(header.tableCount);
    for (auto tableIdx = std::uint16_t {0}; tableIdx < header.tableCount; ++tableIdx)
    {
        auto meta = IndexTableMeta {};
        if (!parseOneTableDescriptor(cursor, meta))
            return false;
        outTables.push_back(std::move(meta));
    }
    return true;
}

bool verifyFooterCrc(std::span<const std::byte> tailBytes,
                     const DirectoryReadRequest& request)
{
    const auto directorySize = tailBytes.size() - indexFooterBytes;
    const auto footerSpan = tailBytes.subspan(directorySize);
    auto footerCursor = ByteCursor {footerSpan};
    const auto expectedFileSize = footerCursor.readU64();
    const auto storedCrc = footerCursor.readU32();
    footerCursor.readU32();
    if (expectedFileSize != request.fileSize)
        return false;
    if (!footerCursor.matchesText({indexFooterMagic}))
        return false;

    auto crc = computeCrc32(tailBytes.subspan(0, directorySize));
    crc = advanceCrc32({crc}, footerSpan.subspan(0, footerCrcCoveredBytes));
    return crc == storedCrc;
}

std::optional<DecodedDirectory>
    readValidatedDirectory(const DirectoryReadRequest& request)
{
    const auto dirOffset = request.header->directoryOffset;
    if (dirOffset < indexHeaderBytes
        || request.fileSize < dirOffset + indexFooterBytes)
        return std::nullopt;

    const auto tailSize = static_cast<std::size_t>(request.fileSize - dirOffset);
    auto tailBytes = std::vector<std::byte>(tailSize);
    if (request.reader->readInto({dirOffset, tailBytes}) != tailSize)
        return std::nullopt;
    if (!verifyFooterCrc(tailBytes, request))
        return std::nullopt;

    const auto directorySize = tailSize - indexFooterBytes;
    auto cursor = ByteCursor {
        std::span<const std::byte> {tailBytes}.subspan(0, directorySize)};
    if (!cursor.hasRemaining(indexLogAnchorBytes))
        return std::nullopt;

    auto decoded = DecodedDirectory {};
    decoded.anchor.logFileId = cursor.readU64();
    decoded.anchor.logModifiedTicks = static_cast<std::int64_t>(cursor.readU64());
    decoded.anchor.lastFrameOffset = cursor.readU64();
    decoded.anchor.lastFrameCrc32 = cursor.readU32();
    cursor.readU32();
    if (!parseDirectoryTables(cursor, *request.header, decoded.tables))
        return std::nullopt;
    if (cursor.position != directorySize)
        return std::nullopt;
    return decoded;
}

bool verifyTailBoundaryStartsFrame(const OpenIndexRequest& request,
                                   const IndexHeader& header)
{
    if (header.indexedLogBytes >= request.logSize)
        return true;
    auto boundaryByte = std::byte {0};
    const auto got = request.logReader->readInto(
        {header.indexedLogBytes, std::span<std::byte> {&boundaryByte, 1}});
    return got == 1 && boundaryByte == framePrefixByte;
}

bool verifyLastIndexedFrameHeader(const OpenIndexRequest& request,
                                  const IndexHeader& header,
                                  const LogAnchor& anchor)
{
    if (anchor.lastFrameOffset == 0
        || anchor.lastFrameOffset >= header.indexedLogBytes)
        return true;

    const auto probeLength =
        std::min<std::uint64_t>(header.indexedLogBytes - anchor.lastFrameOffset,
                                longestFrameHeaderByteCount);
    const auto headerText =
        request.logReader->readBytes(anchor.lastFrameOffset, probeLength);
    const auto newline = headerText.find('\n');
    if (newline == std::string::npos)
        return false;

    const auto parsed =
        parseFrameHeaderLine({std::string_view {headerText}.substr(0, newline)});
    if (!parsed)
        return false;

    const auto frameEnd =
        anchor.lastFrameOffset + parsed->headerByteCount + parsed->payloadByteCount;
    return parsed->crc32 == anchor.lastFrameCrc32
           && frameEnd == header.indexedLogBytes;
}

bool doesLogIdentityMatch(const OpenIndexRequest& request,
                          const IndexHeader& header,
                          const LogAnchor& anchor)
{
    const auto hasBothIds = anchor.logFileId != 0 && request.logStamp.fileId != 0;
    if (hasBothIds && anchor.logFileId != request.logStamp.fileId)
        return false;
    const auto isUnchangedSize = request.logSize == header.indexedLogBytes;
    if (isUnchangedSize && anchor.logModifiedTicks != request.logStamp.modifiedTicks)
        return false;
    return true;
}

bool doesIndexMatchLogAnchor(const OpenIndexRequest& request,
                             const IndexHeader& header,
                             const LogAnchor& anchor)
{
    if (request.logReader == nullptr)
        return false;
    if (!doesLogIdentityMatch(request, header, anchor))
        return false;
    if (!verifyTailBoundaryStartsFrame(request, header))
        return false;
    return verifyLastIndexedFrameHeader(request, header, anchor);
}

bool doesHeaderMatchRequest(const OpenIndexRequest& request,
                            const IndexHeader& header)
{
    if (header.generation != request.expectedGeneration)
        return false;
    if (header.schemaHash != request.expectedSchemaHash)
        return false;
    if (header.tableCount != request.expectedTableCount)
        return false;
    if (header.indexedLogBytes > request.logSize)
        return false;
    return request.logSize - header.indexedLogBytes <= maxTailReplayBytes;
}

BlockRange findCandidateBlockRange(const IndexTableMeta& table,
                                   const IndexLookupQuery& query)
{
    const auto& fences = table.fenceFirstHashes;
    if (fences.empty())
        return {};
    const auto lowerIt =
        std::lower_bound(fences.begin(), fences.end(), query.targetHash);
    const auto upperIt =
        std::upper_bound(fences.begin(), fences.end(), query.targetHash);
    const auto lower = static_cast<std::size_t>(lowerIt - fences.begin());
    const auto upper = static_cast<std::size_t>(upperIt - fences.begin());
    const auto startBlock = lower > 0 ? lower - 1 : 0;
    return BlockRange {startBlock, upper};
}

void decodeBlockSlots(std::span<const std::byte> blockBytes,
                      std::vector<IndexSlot>& outSlots)
{
    const auto slotCount = blockBytes.size() / indexSlotBytes;
    outSlots.resize(slotCount);
    auto cursor = ByteCursor {blockBytes};
    for (auto& slot: outSlots)
    {
        slot.hash = cursor.readU64();
        slot.packedSpan = cursor.readU64();
    }
}

bool appendMatchingSpansFromBlock(const BlockDecodeContext& context,
                                  const IndexLookupQuery& query,
                                  std::vector<RecordSpan>& outSpans)
{
    if (computeCrc32(context.bytes)
        != context.table->blockCrc32s[context.blockIndex])
        return false;

    auto slots = std::vector<IndexSlot> {};
    decodeBlockSlots(context.bytes, slots);
    const auto compareByHash = [](const IndexSlot& slot, std::uint64_t hash)
    { return slot.hash < hash; };
    const auto compareHashToSlot = [](std::uint64_t hash, const IndexSlot& slot)
    { return hash < slot.hash; };

    const auto begin = std::lower_bound(
        slots.begin(), slots.end(), query.targetHash, compareByHash);
    const auto end =
        std::upper_bound(begin, slots.end(), query.targetHash, compareHashToSlot);
    for (auto it = begin; it != end; ++it)
        outSpans.push_back(unpackRecordSpan(it->packedSpan));
    return true;
}

std::size_t computeBatchByteCount(const BatchStreamStep& step)
{
    auto total = std::size_t {0};
    for (auto offset = std::size_t {0}; offset < step.blockCount; ++offset)
    {
        const auto context =
            BlockDecodeContext {step.table, step.startBlock + offset, {}};
        total += getSlotCountInBlock(context) * indexSlotBytes;
    }
    return total;
}

enum class BlockVisitStatus
{
    Continue,
    Stopped,
    Corrupt,
};

BlockVisitStatus
    visitDecodedBatch(const BatchStreamStep& step,
                      std::span<const std::byte> batchBytes,
                      std::vector<IndexSlot>& slotScratch,
                      const std::function<bool(const IndexSlot&)>& onSlot)
{
    auto cursorPos = std::size_t {0};
    for (auto offset = std::size_t {0}; offset < step.blockCount; ++offset)
    {
        const auto blockIndex = step.startBlock + offset;
        const auto context = BlockDecodeContext {step.table, blockIndex, {}};
        const auto byteCount = getSlotCountInBlock(context) * indexSlotBytes;
        const auto blockSlice = batchBytes.subspan(cursorPos, byteCount);
        cursorPos += byteCount;
        if (computeCrc32(blockSlice) != step.table->blockCrc32s[blockIndex])
            return BlockVisitStatus::Corrupt;

        decodeBlockSlots(blockSlice, slotScratch);
        for (const auto& slot: slotScratch)
        {
            if (!onSlot(slot))
                return BlockVisitStatus::Stopped;
        }
    }
    return BlockVisitStatus::Continue;
}
} // namespace

SequentialLogBuffer::SequentialLogBuffer(const LogFileReader& readerToUse)
    : reader(readerToUse)
    , chunk(streamChunkBytes)
{
}

bool SequentialLogBuffer::refillStartingAt(const RecordSpan& span)
{
    const auto chunkEnd = chunkStart + chunkFilled;
    if (span.offset >= chunkStart && span.offset + span.byteLength <= chunkEnd)
        return true;

    chunkStart = span.offset;
    chunkFilled = reader.readInto({chunkStart, chunk});
    return chunkFilled >= span.byteLength;
}

std::optional<std::string_view> SequentialLogBuffer::readSpan(const RecordSpan& span)
{
    if (span.byteLength == 0)
        return std::string_view {};

    if (span.byteLength > chunk.size())
    {
        largeRecordBuffer = reader.readBytes(span.offset, span.byteLength);
        if (largeRecordBuffer.size() != span.byteLength)
            return std::nullopt;
        return std::string_view {largeRecordBuffer};
    }

    if (!refillStartingAt(span))
        return std::nullopt;

    const auto localOffset = static_cast<std::size_t>(span.offset - chunkStart);
    const auto* const dataPtr =
        reinterpret_cast<const char*>(chunk.data() + localOffset);
    return std::string_view {dataPtr, span.byteLength};
}

std::shared_ptr<const LogIndex>
    LogIndex::openValidated(const OpenIndexRequest& request)
{
    auto openedReader = std::make_shared<LogFileReader>(request.indexPath);
    if (!openedReader->isOpen())
        return nullptr;

    const auto fileSize = openedReader->getSize();
    if (fileSize < indexHeaderBytes + indexFooterBytes)
        return nullptr;

    auto headerBytes = std::array<std::byte, indexHeaderBytes> {};
    if (openedReader->readInto({0, headerBytes}) != indexHeaderBytes)
        return nullptr;

    auto index = std::make_shared<LogIndex>(ConstructTag {});
    if (!decodeIndexHeader(headerBytes, index->header))
        return nullptr;
    if (!doesHeaderMatchRequest(request, index->header))
        return nullptr;

    auto directory =
        readValidatedDirectory({openedReader.get(), &index->header, fileSize});
    if (!directory)
        return nullptr;
    if (!doesIndexMatchLogAnchor(request, index->header, directory->anchor))
        return nullptr;

    index->anchor = directory->anchor;
    index->tables = std::move(directory->tables);
    index->reader = std::move(openedReader);
    return index;
}

IndexLookupResult LogIndex::findCandidateSpans(const IndexLookupQuery& query) const
{
    auto result = IndexLookupResult {};
    if (query.tableIndex >= tables.size())
        return result;

    const auto& table = tables[query.tableIndex];
    const auto range = findCandidateBlockRange(table, query);
    auto blockBuffer = std::array<std::byte, indexBlockBytes> {};
    for (auto blockIdx = range.startBlock; blockIdx < range.endBlock; ++blockIdx)
    {
        const auto byteCount =
            getSlotCountInBlock({&table, blockIdx, {}}) * indexSlotBytes;
        const auto fileOffset =
            table.dataOffset + std::uint64_t {blockIdx} * indexBlockBytes;
        const auto slice = std::span<std::byte> {blockBuffer.data(), byteCount};
        const auto isValid = reader->readInto({fileOffset, slice}) == byteCount
                             && appendMatchingSpansFromBlock(
                                 {&table, blockIdx, slice}, query, result.spans);
        if (!isValid)
        {
            result.isIndexCorrupt = true;
            result.spans.clear();
            return result;
        }
    }
    return result;
}

bool LogIndex::streamTableSlots(
    std::size_t tableIndex,
    const std::function<bool(const IndexSlot&)>& onSlot) const
{
    if (tableIndex >= tables.size())
        return false;

    const auto& table = tables[tableIndex];
    auto batchBuffer = std::vector<std::byte>(slotBatchReadCount * indexBlockBytes);
    auto slotScratch = std::vector<IndexSlot> {};
    for (auto blockIdx = std::size_t {0}; blockIdx < table.blockCount;
         blockIdx += slotBatchReadCount)
    {
        const auto blocksHere =
            std::min(slotBatchReadCount, table.blockCount - blockIdx);
        const auto step = BatchStreamStep {&table, blockIdx, blocksHere};
        const auto bytesToRead = computeBatchByteCount(step);
        const auto fileOffset =
            table.dataOffset + std::uint64_t {blockIdx} * indexBlockBytes;
        const auto span = std::span<std::byte> {batchBuffer.data(), bytesToRead};
        if (reader->readInto({fileOffset, span}) != bytesToRead)
            return false;

        const auto status = visitDecodedBatch(step, span, slotScratch, onSlot);
        if (status == BlockVisitStatus::Corrupt)
            return false;
        if (status == BlockVisitStatus::Stopped)
            return true;
    }
    return true;
}
} // namespace emberstore::detail
