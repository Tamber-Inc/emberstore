#include "LogFormat.h"

#include <algorithm>
#include <atomic>
#include <charconv>
#include <limits>

namespace emberstore::detail
{
namespace
{
constexpr auto lineEnd = '\n';
constexpr auto fieldDelimiter = ':';
constexpr auto framePrefix = '@';
constexpr auto setRecordPrefix = '+';
constexpr auto removeRecordPrefix = '-';

struct ParsedRecordPrefix
{
    bool isSet = false;
    std::string_view id;
    std::uint32_t expectedCrc = 0;
    std::size_t afterCrcPos = 0;
};

struct FrameHeaderFields
{
    std::string_view sizeText;
    std::string_view crcText;
    std::string_view countText;
};

std::span<const std::byte> viewTextAsBytes(const ByteText& input)
{
    return std::as_bytes(std::span {input.text.data(), input.text.size()});
}

bool parseUnsigned64(const ByteText& input, std::uint64_t& outValue)
{
    if (input.text.empty())
        return false;
    const auto* const begin = input.text.data();
    const auto* const end = begin + input.text.size();
    const auto result = std::from_chars(begin, end, outValue);
    return result.ec == std::errc {} && result.ptr == end;
}

bool parseUnsigned32(const ByteText& input, std::uint32_t& outValue)
{
    auto wide = std::uint64_t {0};
    if (!parseUnsigned64(input, wide))
        return false;
    if (wide > std::numeric_limits<std::uint32_t>::max())
        return false;
    outValue = static_cast<std::uint32_t>(wide);
    return true;
}

bool hasStringField(const Miro::Json::Object& object, const ByteText& key)
{
    const auto* const found = Miro::Json::find(object, key.text);
    return found != nullptr && found->isString();
}

bool hasIntegerField(const Miro::Json::Object& object, const ByteText& key)
{
    const auto* const found = Miro::Json::find(object, key.text);
    return found != nullptr && found->isInteger();
}

bool isValidLogHeader(const LogHeader& header)
{
    if (header.format != logFormatName)
        return false;
    if (header.version != logFormatVersion)
        return false;
    return header.generation >= 1;
}

std::optional<LogHeader> parseHeaderJson(const ByteText& line)
{
    try
    {
        const auto json = Miro::Json::parse(line.text);
        if (!json.isObject())
            return std::nullopt;
        const auto& object = json.asObject();
        if (!hasStringField(object, {"format"}))
            return std::nullopt;
        if (!hasIntegerField(object, {"version"}))
            return std::nullopt;
        if (!hasIntegerField(object, {"generation"}))
            return std::nullopt;
        auto header = Miro::createFromJSON<LogHeader>(json);
        if (!isValidLogHeader(header))
            return std::nullopt;
        return header;
    }
    catch (...)
    {
        return std::nullopt;
    }
}

std::uint32_t computeSetRecordCrc(const SetRecordInput& input)
{
    auto crc = advanceCrc32({0}, viewTextAsBytes({input.id}));
    constexpr auto separator = std::byte {fieldDelimiter};
    crc = advanceCrc32({crc}, std::span<const std::byte> {&separator, 1});
    return advanceCrc32({crc}, viewTextAsBytes({input.compactJson}));
}

std::optional<FrameHeaderFields> splitFrameHeaderFields(const ByteText& line)
{
    if (line.text.empty() || line.text.front() != framePrefix)
        return std::nullopt;
    const auto body = line.text.substr(1);
    const auto firstColon = body.find(fieldDelimiter);
    if (firstColon == std::string_view::npos)
        return std::nullopt;
    const auto secondColon = body.find(fieldDelimiter, firstColon + 1);
    if (secondColon == std::string_view::npos)
        return std::nullopt;

    return FrameHeaderFields {
        body.substr(0, firstColon),
        body.substr(firstColon + 1, secondColon - firstColon - 1),
        body.substr(secondColon + 1)};
}

ScannedFrame classifyMissingHeaderNewline(const ByteText& headerBytes,
                                          const FrameScanCursor& cursor)
{
    auto scanned = ScannedFrame {};
    const auto remaining = cursor.fileSize - cursor.offset;
    const auto startsLikeFrame = !headerBytes.text.empty()
                                 && (headerBytes.text.front() == framePrefix
                                     || headerBytes.text.front() == '\0');
    if (remaining < longestFrameHeaderByteCount && startsLikeFrame)
    {
        scanned.status = FrameScanStatus::TornTail;
        return scanned;
    }
    scanned.status = FrameScanStatus::Corrupt;
    scanned.corruptionReason = "malformed or overly long frame header";
    return scanned;
}

ScannedFrame readAndVerifyFramePayload(const LogFileReader& reader,
                                       const FrameHeader& parsedHeader,
                                       const FrameScanCursor& cursor)
{
    auto scanned = ScannedFrame {};
    const auto payloadStart = cursor.offset + parsedHeader.headerByteCount;
    if (parsedHeader.payloadByteCount > cursor.fileSize - payloadStart)
    {
        scanned.status = FrameScanStatus::TornTail;
        return scanned;
    }

    auto payload = reader.readBytes(payloadStart, parsedHeader.payloadByteCount);
    if (payload.size() != parsedHeader.payloadByteCount)
    {
        scanned.status = FrameScanStatus::TornTail;
        return scanned;
    }

    const auto frameEnd = payloadStart + parsedHeader.payloadByteCount;
    if (computeCrc32Text({payload}) != parsedHeader.crc32)
    {
        if (frameEnd == cursor.fileSize)
            scanned.status = FrameScanStatus::TornTail;
        else
        {
            scanned.status = FrameScanStatus::Corrupt;
            scanned.corruptionReason = "frame payload CRC32 mismatch";
        }
        return scanned;
    }

    scanned.status = FrameScanStatus::Ok;
    scanned.header = parsedHeader;
    scanned.frameOffset = cursor.offset;
    scanned.payloadOffset = payloadStart;
    scanned.frameByteCount =
        parsedHeader.headerByteCount + parsedHeader.payloadByteCount;
    scanned.payload = std::move(payload);
    return scanned;
}

struct RecordIdSlice
{
    bool isSet = false;
    std::string_view id;
    std::size_t crcColonPos = 0;
};

std::optional<RecordIdSlice> parseRecordIdSlice(const ByteText& slice)
{
    if (slice.text.empty())
        return std::nullopt;
    const auto kind = slice.text.front();
    if (kind != setRecordPrefix && kind != removeRecordPrefix)
        return std::nullopt;

    const auto firstColon = slice.text.find(fieldDelimiter, 1);
    if (firstColon == std::string_view::npos)
        return std::nullopt;

    auto idByteCount = std::uint64_t {0};
    if (!parseUnsigned64({slice.text.substr(1, firstColon - 1)}, idByteCount))
        return std::nullopt;

    const auto idStart = firstColon + 1;
    const auto minimumTail = 1 + crcHexDigitCount + 1;
    if (idByteCount > slice.text.size() - idStart
        || slice.text.size() - idStart - idByteCount < minimumTail)
    {
        return std::nullopt;
    }

    const auto idLength = static_cast<std::size_t>(idByteCount);
    return RecordIdSlice {kind == setRecordPrefix,
                          slice.text.substr(idStart, idLength),
                          idStart + idLength};
}

std::optional<ParsedRecordPrefix> parseRecordPrefix(const ByteText& slice)
{
    const auto idSlice = parseRecordIdSlice(slice);
    if (!idSlice || slice.text[idSlice->crcColonPos] != fieldDelimiter)
        return std::nullopt;

    const auto crc = parseHexCrc32(
        {slice.text.substr(idSlice->crcColonPos + 1, crcHexDigitCount)});
    if (!crc)
        return std::nullopt;

    return ParsedRecordPrefix {idSlice->isSet,
                               idSlice->id,
                               *crc,
                               idSlice->crcColonPos + 1 + crcHexDigitCount};
}

std::optional<ParsedRecord> finishRemoveRecord(const ByteText& slice,
                                               const ParsedRecordPrefix& prefix)
{
    if (slice.text[prefix.afterCrcPos] != lineEnd)
        return std::nullopt;
    if (computeCrc32Text({prefix.id}) != prefix.expectedCrc)
        return std::nullopt;

    const auto length = prefix.afterCrcPos + 1;
    if (length > maxSpanByteLength)
        return std::nullopt;

    auto record = ParsedRecord {};
    record.isSet = false;
    record.id = prefix.id;
    record.byteLength = static_cast<std::uint32_t>(length);
    return record;
}

std::optional<ParsedRecord> finishSetRecord(const ByteText& slice,
                                            const ParsedRecordPrefix& prefix)
{
    if (slice.text[prefix.afterCrcPos] != fieldDelimiter)
        return std::nullopt;
    const auto jsonStart = prefix.afterCrcPos + 1;
    const auto newlinePos = slice.text.find(lineEnd, jsonStart);
    if (newlinePos == std::string_view::npos)
        return std::nullopt;

    const auto json = slice.text.substr(jsonStart, newlinePos - jsonStart);
    if (computeSetRecordCrc({prefix.id, json}) != prefix.expectedCrc)
        return std::nullopt;

    const auto length = newlinePos + 1;
    if (length > maxSpanByteLength)
        return std::nullopt;

    auto record = ParsedRecord {};
    record.isSet = true;
    record.id = prefix.id;
    record.json = json;
    record.byteLength = static_cast<std::uint32_t>(length);
    return record;
}
} // namespace

eacp::FilePath deriveIndexPath(const eacp::FilePath& logPath)
{
    constexpr auto logSuffix = std::string_view {".log"};
    constexpr auto indexSuffix = std::string_view {".idx"};
    const auto& raw = logPath.str();
    if (raw.size() >= logSuffix.size()
        && std::string_view {raw}.ends_with(logSuffix))
    {
        const auto stem = raw.substr(0, raw.size() - logSuffix.size());
        return eacp::FilePath {stem + std::string {indexSuffix}};
    }
    return eacp::FilePath {raw + std::string {indexSuffix}};
}

eacp::FilePath makeUniqueTempPath(const TempPathRequest& request)
{
    static auto sequence = std::atomic<std::uint64_t> {0};
    const auto id = sequence.fetch_add(1, std::memory_order_relaxed);
    return eacp::FilePath {request.target.str() + "." + std::string {request.tag}
                           + "." + std::to_string(getCurrentProcessId()) + "."
                           + std::to_string(id) + ".tmp"};
}

std::string makeLogHeaderLine(const LogHeader& header)
{
    return Miro::toJSONString(header) + lineEnd;
}

std::string makeLogHeaderLineForGeneration(std::int64_t generation)
{
    return makeLogHeaderLine(
        LogHeader {std::string {logFormatName}, logFormatVersion, generation});
}

HeaderLineResult readLogHeaderLine(const LogFileReader& reader,
                                   const FrameScanCursor& cursor)
{
    const auto probeLength = std::min(cursor.fileSize, longestHeaderLineByteCount);
    const auto bytes = reader.readBytes(0, probeLength);
    const auto headerEnd = bytes.find(lineEnd);
    auto result = HeaderLineResult {};
    if (headerEnd == std::string::npos)
    {
        if (cursor.fileSize >= longestHeaderLineByteCount)
            result.corruption = "the first line is too long to be a header";
        else
            result.isTorn = true;
        return result;
    }

    const auto header =
        parseHeaderJson({std::string_view {bytes}.substr(0, headerEnd)});
    if (!header)
    {
        result.corruption =
            "the first line is not an emberstore-log version 2 header";
        return result;
    }
    result.header = *header;
    result.byteCountWithNewline = headerEnd + 1;
    return result;
}

std::optional<FrameHeader> parseFrameHeaderLine(const ByteText& line)
{
    const auto fields = splitFrameHeaderFields(line);
    if (!fields)
        return std::nullopt;

    auto header = FrameHeader {};
    const auto crc = parseHexCrc32({fields->crcText});
    if (!crc || !parseUnsigned64({fields->sizeText}, header.payloadByteCount))
        return std::nullopt;
    if (!parseUnsigned32({fields->countText}, header.recordCount))
        return std::nullopt;
    if (header.recordCount == 0 || header.payloadByteCount == 0)
        return std::nullopt;

    header.crc32 = *crc;
    header.headerByteCount = line.text.size() + 1;
    return header;
}

std::string makeFrameHeaderLine(const FrameHeader& header)
{
    auto line = std::string {};
    line.push_back(framePrefix);
    line += std::to_string(header.payloadByteCount);
    line.push_back(fieldDelimiter);
    line += formatHexCrc32({header.crc32});
    line.push_back(fieldDelimiter);
    line += std::to_string(header.recordCount);
    line.push_back(lineEnd);
    return line;
}

std::string wrapPayloadAsFrame(const FramePayloadSlice& slice)
{
    auto header = FrameHeader {};
    header.payloadByteCount = slice.payload.size();
    header.crc32 = computeCrc32Text({slice.payload});
    header.recordCount = slice.recordCount;
    auto frame = makeFrameHeaderLine(header);
    frame.append(slice.payload);
    return frame;
}

ScannedFrame scanNextFrame(const LogFileReader& reader,
                           const FrameScanCursor& cursor)
{
    if (cursor.offset >= cursor.fileSize)
        return {};

    const auto remaining = cursor.fileSize - cursor.offset;
    const auto probeLength = std::min(remaining, longestFrameHeaderByteCount);
    const auto headerBytes = reader.readBytes(cursor.offset, probeLength);
    const auto newlinePos = headerBytes.find(lineEnd);
    if (newlinePos == std::string::npos)
        return classifyMissingHeaderNewline({headerBytes}, cursor);

    const auto parsedHeader =
        parseFrameHeaderLine({std::string_view {headerBytes}.substr(0, newlinePos)});
    if (!parsedHeader)
    {
        auto corrupt = ScannedFrame {};
        corrupt.status = FrameScanStatus::Corrupt;
        corrupt.corruptionReason = "invalid frame header syntax";
        return corrupt;
    }

    return readAndVerifyFramePayload(reader, *parsedHeader, cursor);
}

bool appendSetRecord(std::string& payload, const SetRecordInput& input)
{
    const auto crcText = formatHexCrc32({computeSetRecordCrc(input)});
    const auto idLenText = std::to_string(input.id.size());
    const auto recordLength = 1 + idLenText.size() + 1 + input.id.size() + 1
                              + crcText.size() + 1 + input.compactJson.size() + 1;
    if (recordLength > maxSpanByteLength)
        return false;

    payload.push_back(setRecordPrefix);
    payload.append(idLenText);
    payload.push_back(fieldDelimiter);
    payload.append(input.id);
    payload.push_back(fieldDelimiter);
    payload.append(crcText);
    payload.push_back(fieldDelimiter);
    payload.append(input.compactJson);
    payload.push_back(lineEnd);
    return true;
}

bool appendRemoveRecord(std::string& payload, const ByteText& id)
{
    const auto crcText = formatHexCrc32({computeCrc32Text(id)});
    const auto idLenText = std::to_string(id.text.size());
    const auto recordLength =
        1 + idLenText.size() + 1 + id.text.size() + 1 + crcText.size() + 1;
    if (recordLength > maxSpanByteLength)
        return false;

    payload.push_back(removeRecordPrefix);
    payload.append(idLenText);
    payload.push_back(fieldDelimiter);
    payload.append(id.text);
    payload.push_back(fieldDelimiter);
    payload.append(crcText);
    payload.push_back(lineEnd);
    return true;
}

std::optional<ParsedRecord> parseRecordLine(const ByteText& slice)
{
    const auto prefix = parseRecordPrefix(slice);
    if (!prefix)
        return std::nullopt;
    if (!prefix->isSet)
        return finishRemoveRecord(slice, *prefix);
    return finishSetRecord(slice, *prefix);
}

bool parseAllFrameRecords(const FramePayloadSlice& slice,
                          std::vector<ParsedRecord>& outRecords)
{
    outRecords.clear();
    outRecords.reserve(slice.recordCount);
    auto offset = std::size_t {0};
    while (offset < slice.payload.size())
    {
        auto parsed = parseRecordLine({slice.payload.substr(offset)});
        if (!parsed)
            return false;
        parsed->offsetInPayload = offset;
        offset += parsed->byteLength;
        outRecords.push_back(*parsed);
    }
    return outRecords.size() == slice.recordCount;
}
} // namespace emberstore::detail
