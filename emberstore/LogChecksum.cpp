#include "LogChecksum.h"

#include <array>
#include <charconv>
#include <cstring>

namespace emberstore::detail
{
namespace
{
constexpr auto crc32Polynomial = std::uint32_t {0xEDB88320u};
constexpr auto crc32TableSize = std::size_t {256};
constexpr auto crc32InitialXor = std::uint32_t {0xFFFFFFFFu};
constexpr auto bitsPerByte = 8u;
constexpr auto byteMask = std::uint32_t {0xFFu};
constexpr auto hexNibbleMask = std::uint32_t {0x0Fu};
constexpr auto hexNibbleShiftBits = 4u;
constexpr auto hexBase = 16;
constexpr auto fieldDelimiter = ':';

constexpr auto hashChunkBytes = std::size_t {16};
constexpr auto totalBits64 = 64u;
constexpr auto murmurConstant1 = std::uint64_t {0x87c37b91114253d5ULL};
constexpr auto murmurConstant2 = std::uint64_t {0x4cf5ad432745937fULL};
constexpr auto murmurMixMultiplier1 = std::uint64_t {0xff51afd7ed558ccdULL};
constexpr auto murmurMixMultiplier2 = std::uint64_t {0xc4ceb9fe1a85ec53ULL};
constexpr auto murmurFinalShift = 33u;
constexpr auto murmurRotate1 = 31u;
constexpr auto murmurRotate2 = 27u;
constexpr auto murmurRotate3 = 33u;
constexpr auto murmurCombineMultiplier = std::uint64_t {5};
constexpr auto murmurCombineOffset1 = std::uint64_t {0x52dce729ULL};
constexpr auto murmurCombineOffset2 = std::uint64_t {0x38495ab5ULL};
constexpr auto hashSeedLow = std::uint64_t {0x9e3779b97f4a7c15ULL};
constexpr auto hashSeedHigh = std::uint64_t {0xbf58476d1ce4e5b9ULL};
constexpr auto schemaHashSeed = std::uint64_t {0x517cc1b727220a95ULL};

constexpr std::array<std::uint32_t, crc32TableSize> buildCrc32Table()
{
    auto table = std::array<std::uint32_t, crc32TableSize> {};
    for (auto entry = std::uint32_t {0}; entry < crc32TableSize; ++entry)
    {
        auto crc = entry;
        for (auto bit = 0u; bit < bitsPerByte; ++bit)
        {
            if ((crc & 1u) != 0u)
                crc = (crc >> 1u) ^ crc32Polynomial;
            else
                crc >>= 1u;
        }
        table[entry] = crc;
    }
    return table;
}

constexpr auto crc32Table = buildCrc32Table();

struct HashBlockWords
{
    std::uint64_t first = 0;
    std::uint64_t second = 0;
};

struct RotateSpec
{
    std::uint64_t value = 0;
    unsigned int bits = 0;
};

std::uint64_t rotateLeft64(const RotateSpec& spec)
{
    return (spec.value << spec.bits) | (spec.value >> (totalBits64 - spec.bits));
}

// MurmurHash3 64-bit finalizer for full avalanche across all output bits.
std::uint64_t finalizeHash64(const Hash128& lane, bool pickHigh)
{
    auto value = pickHigh ? lane.high : lane.low;
    value ^= value >> murmurFinalShift;
    value *= murmurMixMultiplier1;
    value ^= value >> murmurFinalShift;
    value *= murmurMixMultiplier2;
    value ^= value >> murmurFinalShift;
    return value;
}

HashBlockWords readHashBlock(std::span<const std::byte> block)
{
    auto words = HashBlockWords {};
    std::memcpy(&words.first, block.data(), sizeof(words.first));
    std::memcpy(
        &words.second, block.data() + sizeof(words.first), sizeof(words.second));
    return words;
}

void mixMurmurBlock(Hash128& state, const HashBlockWords& words)
{
    auto k1 = words.first * murmurConstant1;
    k1 = rotateLeft64({k1, murmurRotate1}) * murmurConstant2;
    state.low ^= k1;
    state.low = rotateLeft64({state.low, murmurRotate2}) + state.high;
    state.low = state.low * murmurCombineMultiplier + murmurCombineOffset1;

    auto k2 = words.second * murmurConstant2;
    k2 = rotateLeft64({k2, murmurRotate3}) * murmurConstant1;
    state.high ^= k2;
    state.high = rotateLeft64({state.high, murmurRotate1}) + state.low;
    state.high = state.high * murmurCombineMultiplier + murmurCombineOffset2;
}

void mixMurmurTail(Hash128& state, std::span<const std::byte> tail)
{
    auto k1 = std::uint64_t {0};
    auto k2 = std::uint64_t {0};
    for (auto index = tail.size(); index > 0; --index)
    {
        const auto pos = index - 1;
        const auto byteValue = std::to_integer<std::uint64_t>(tail[pos]);
        if (pos >= sizeof(std::uint64_t))
            k2 = (k2 << bitsPerByte) | byteValue;
        else
            k1 = (k1 << bitsPerByte) | byteValue;
    }
    if (tail.size() > sizeof(std::uint64_t))
        state.high ^=
            rotateLeft64({k2 * murmurConstant2, murmurRotate3}) * murmurConstant1;
    if (!tail.empty())
        state.low ^=
            rotateLeft64({k1 * murmurConstant1, murmurRotate1}) * murmurConstant2;
}

std::span<const std::byte> viewAsBytes(const ByteText& input)
{
    return std::as_bytes(std::span {input.text.data(), input.text.size()});
}
} // namespace

std::uint32_t advanceCrc32(const Crc32State& state, std::span<const std::byte> bytes)
{
    auto crc = state.value ^ crc32InitialXor;
    for (const auto rawByte: bytes)
    {
        const auto value = std::to_integer<std::uint32_t>(rawByte);
        const auto tableIndex = (crc ^ value) & byteMask;
        crc = (crc >> bitsPerByte) ^ crc32Table[tableIndex];
    }
    return crc ^ crc32InitialXor;
}

std::uint32_t computeCrc32(std::span<const std::byte> bytes)
{
    return advanceCrc32({0}, bytes);
}

std::uint32_t computeCrc32Text(const ByteText& input)
{
    return computeCrc32(viewAsBytes(input));
}

Hash128 computeHash128(const ByteText& input)
{
    auto state = Hash128 {hashSeedLow, hashSeedHigh};
    const auto allBytes = viewAsBytes(input);
    const auto blockCount = allBytes.size() / hashChunkBytes;
    for (auto index = std::size_t {0}; index < blockCount; ++index)
    {
        const auto block = allBytes.subspan(index * hashChunkBytes, hashChunkBytes);
        mixMurmurBlock(state, readHashBlock(block));
    }

    mixMurmurTail(state, allBytes.subspan(blockCount * hashChunkBytes));

    const auto length = static_cast<std::uint64_t>(allBytes.size());
    state.low ^= length;
    state.high ^= length;
    state.low += state.high;
    state.high += state.low;
    state.low = finalizeHash64(state, false);
    state.high = finalizeHash64(state, true);
    state.low += state.high;
    state.high += state.low;
    return state;
}

std::uint64_t computeHash64(const ByteText& input)
{
    return computeHash128(input).low;
}

std::uint64_t computeSchemaHash(std::span<const std::string> fieldNames)
{
    auto encoded = std::to_string(fieldNames.size());
    for (const auto& name: fieldNames)
    {
        encoded.push_back(fieldDelimiter);
        encoded += std::to_string(name.size());
        encoded.push_back(fieldDelimiter);
        encoded += name;
    }
    return computeHash64({encoded}) ^ schemaHashSeed;
}

std::string formatHexCrc32(const Crc32State& crc)
{
    constexpr auto hexDigits = std::string_view {"0123456789abcdef"};
    auto remaining = crc.value;
    auto out = std::string(crcHexDigitCount, '0');
    for (auto position = crcHexDigitCount; position > 0; --position)
    {
        const auto nibble = static_cast<std::size_t>(remaining & hexNibbleMask);
        out[position - 1] = hexDigits[nibble];
        remaining >>= hexNibbleShiftBits;
    }
    return out;
}

std::optional<std::uint32_t> parseHexCrc32(const ByteText& input)
{
    if (input.text.size() != crcHexDigitCount)
        return std::nullopt;
    auto value = std::uint32_t {0};
    const auto* const begin = input.text.data();
    const auto* const end = begin + input.text.size();
    const auto result = std::from_chars(begin, end, value, hexBase);
    if (result.ec != std::errc {} || result.ptr != end)
        return std::nullopt;
    return value;
}
} // namespace emberstore::detail
