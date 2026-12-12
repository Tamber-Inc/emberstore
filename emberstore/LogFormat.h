#pragma once

#include "LogChecksum.h"
#include "LogFileIO.h"

#include <Miro/Reflect.h>
#include <eacp/Core/Utils/FilePath.h>

#include <concepts>
#include <cstddef>
#include <cstdint>
#include <optional>
#include <span>
#include <string>
#include <string_view>
#include <type_traits>
#include <vector>

namespace emberstore::detail
{
inline constexpr auto logFormatName = std::string_view {"emberstore-log"};
inline constexpr auto logFormatVersion = 2;
inline constexpr auto longestHeaderLineByteCount = std::uint64_t {256};
inline constexpr auto longestFrameHeaderByteCount = std::uint64_t {64};
inline constexpr auto spanLengthBits = 24u;
inline constexpr auto maxSpanByteLength = (std::uint32_t {1} << spanLengthBits) - 1u;
inline constexpr auto maxSpanOffset = (std::uint64_t {1} << 40u) - 1u;
inline constexpr auto spanLengthMask = std::uint64_t {maxSpanByteLength};
inline constexpr auto compactionFrameRecordLimit = std::uint32_t {256};
inline constexpr auto streamChunkBytes = std::size_t {512 * 1024};

struct RecordSpan
{
    std::uint64_t offset = 0;
    std::uint32_t byteLength = 0;

    bool operator==(const RecordSpan&) const = default;
};

struct LogHeader
{
    std::string format;
    int version = 0;
    std::int64_t generation = 0;

    MIRO_REFLECT(format, version, generation)
};

struct HeaderLineResult
{
    bool isTorn = false;
    std::string_view corruption;
    LogHeader header;
    std::uint64_t byteCountWithNewline = 0;
};

struct FrameHeader
{
    std::uint64_t payloadByteCount = 0;
    std::uint32_t crc32 = 0;
    std::uint32_t recordCount = 0;
    std::uint64_t headerByteCount = 0;
};

enum class FrameScanStatus
{
    Ok,
    EndOfFile,
    TornTail,
    Corrupt,
};

struct FrameScanCursor
{
    std::uint64_t offset = 0;
    std::uint64_t fileSize = 0;
};

struct ScannedFrame
{
    FrameScanStatus status = FrameScanStatus::EndOfFile;
    FrameHeader header;
    std::uint64_t frameOffset = 0;
    std::uint64_t payloadOffset = 0;
    std::uint64_t frameByteCount = 0;
    std::string_view corruptionReason;
    std::string payload;
};

struct ParsedRecord
{
    bool isSet = false;
    std::string_view id;
    std::string_view json;
    std::uint64_t offsetInPayload = 0;
    std::uint32_t byteLength = 0;
};

struct SetRecordInput
{
    std::string_view id;
    std::string_view compactJson;
};

struct FramePayloadSlice
{
    std::string_view payload;
    std::uint32_t recordCount = 0;
};

struct TempPathRequest
{
    eacp::FilePath target;
    std::string_view tag;
};

// Packs a 40-bit byte offset in the upper bits and a 24-bit byte length in the
// lower bits so sorting packed spans sorts by ascending file offset.
inline std::uint64_t packRecordSpan(const RecordSpan& span)
{
    const auto shiftedOffset = span.offset << spanLengthBits;
    const auto maskedLength =
        static_cast<std::uint64_t>(span.byteLength) & spanLengthMask;
    return shiftedOffset | maskedLength;
}

inline RecordSpan unpackRecordSpan(std::uint64_t packed)
{
    const auto offset = packed >> spanLengthBits;
    const auto byteLength = static_cast<std::uint32_t>(packed & spanLengthMask);
    return RecordSpan {offset, byteLength};
}

eacp::FilePath deriveIndexPath(const eacp::FilePath& logPath);
eacp::FilePath makeUniqueTempPath(const TempPathRequest& request);

std::string makeLogHeaderLine(const LogHeader& header);
std::string makeLogHeaderLineForGeneration(std::int64_t generation);
HeaderLineResult readLogHeaderLine(const LogFileReader& reader,
                                   const FrameScanCursor& cursor);

std::optional<FrameHeader> parseFrameHeaderLine(const ByteText& line);
std::string makeFrameHeaderLine(const FrameHeader& header);
std::string wrapPayloadAsFrame(const FramePayloadSlice& slice);

ScannedFrame scanNextFrame(const LogFileReader& reader,
                           const FrameScanCursor& cursor);

bool appendSetRecord(std::string& payload, const SetRecordInput& input);
bool appendRemoveRecord(std::string& payload, const ByteText& id);

std::optional<ParsedRecord> parseRecordLine(const ByteText& slice);
bool parseAllFrameRecords(const FramePayloadSlice& slice,
                          std::vector<ParsedRecord>& outRecords);

template <typename Inner>
bool doesJsonMatchPrimitiveType(const Miro::JSON& json)
{
    if constexpr (std::same_as<Inner, bool>)
        return json.isBool();
    else if constexpr (std::is_arithmetic_v<Inner>)
        return json.isNumber();
    else if constexpr (std::is_enum_v<Inner>)
        return json.isString() || json.isNumber();
    else if constexpr (std::same_as<Inner, std::string>)
        return json.isString();
    else
        return !json.isNull();
}

template <typename T>
bool doesJsonMatchExpectedType(const Miro::JSON& json)
{
    if constexpr (Miro::Detail::isOptional<T>())
    {
        if (json.isNull())
            return true;
    }

    constexpr auto shape = Miro::Detail::shapeOf<T>();
    if constexpr (shape == Miro::Shape::Raw)
        return true;
    else if constexpr (shape == Miro::Shape::Object || shape == Miro::Shape::Map)
        return json.isObject();
    else if constexpr (shape == Miro::Shape::Array)
        return json.isArray();
    else
        return doesJsonMatchPrimitiveType<typename Miro::Detail::InnerOf<T>::type>(
            json);
}

template <typename T>
std::optional<T> parseTypedRecordJson(std::string_view jsonText)
{
    try
    {
        const auto json = Miro::Json::parse(jsonText);
        if (!doesJsonMatchExpectedType<T>(json))
            return std::nullopt;
        return Miro::createFromJSON<T>(json);
    }
    catch (...)
    {
        return std::nullopt;
    }
}
} // namespace emberstore::detail
