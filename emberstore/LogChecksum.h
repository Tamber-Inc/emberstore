#pragma once

#include <cstddef>
#include <cstdint>
#include <optional>
#include <span>
#include <string>
#include <string_view>

namespace emberstore::detail
{
inline constexpr auto crcHexDigitCount = std::size_t {8};

struct Hash128
{
    std::uint64_t low = 0;
    std::uint64_t high = 0;

    bool operator==(const Hash128&) const = default;
};

struct Crc32State
{
    std::uint32_t value = 0;
};

struct ByteText
{
    std::string_view text;
};

std::uint32_t advanceCrc32(const Crc32State& state,
                           std::span<const std::byte> bytes);
std::uint32_t computeCrc32(std::span<const std::byte> bytes);
std::uint32_t computeCrc32Text(const ByteText& input);

Hash128 computeHash128(const ByteText& input);
std::uint64_t computeHash64(const ByteText& input);
std::uint64_t computeSchemaHash(std::span<const std::string> fieldNames);

std::string formatHexCrc32(const Crc32State& crc);
std::optional<std::uint32_t> parseHexCrc32(const ByteText& input);
} // namespace emberstore::detail
