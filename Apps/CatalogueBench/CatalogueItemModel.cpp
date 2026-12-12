#include "CatalogueItemModel.h"

#include <algorithm>
#include <array>
#include <limits>

namespace emberstore::catalogue_bench
{
namespace detail
{
inline constexpr auto fnvOffsetBasis64 = std::uint64_t {14695981039346656037ULL};
inline constexpr auto fnvPrime64 = std::uint64_t {1099511628211ULL};
inline constexpr auto splitMixIncrement = std::uint64_t {0x9E3779B97F4A7C15ULL};
inline constexpr auto splitMixMultiplierA = std::uint64_t {0xBF58476D1CE4E5B9ULL};
inline constexpr auto splitMixMultiplierB = std::uint64_t {0x94D049BB133111EBULL};
inline constexpr auto splitMixShiftA = 30u;
inline constexpr auto splitMixShiftB = 27u;
inline constexpr auto splitMixShiftC = 31u;

inline constexpr auto hexDigitsPerWord = std::size_t {16};
inline constexpr auto hexWordCount = std::size_t {4};
inline constexpr auto hexStringLength = hexDigitsPerWord * hexWordCount;
inline constexpr auto nibbleMask = std::uint64_t {0xFu};
inline constexpr auto bitsPerNibble = 4u;
inline constexpr auto hexAlphabet = std::string_view {"0123456789abcdef"};

inline constexpr auto sharedInputKeyDomain = std::uint64_t {0x5348415245440001ULL};
inline constexpr auto uniqueInputKeyDomain = std::uint64_t {0x554E495155450002ULL};
inline constexpr auto vectorHashDomain = std::uint64_t {0x564543544F520003ULL};
inline constexpr auto fileSizeDomain = std::uint64_t {0x53495A45444F0004ULL};
inline constexpr auto revisionHashSalt = std::uint64_t {0x517CC1B727220A95ULL};

inline constexpr auto clapModelVersion = std::string_view {"clap-htsat-unfused-v1"};
inline constexpr auto oneShotSampleType = std::string_view {"one-shot"};
inline constexpr auto loopSampleType = std::string_view {"loop"};
inline constexpr auto itemsPerPack = std::size_t {10'000};
inline constexpr auto packVarietyCount = std::size_t {500};
inline constexpr auto itemsPerFolder = std::size_t {100};
inline constexpr auto foldersPerPack = std::size_t {100};
inline constexpr auto unembeddedOffsetStride = std::size_t {6};
inline constexpr auto unembeddedOffsetRemainder = std::size_t {5};
inline constexpr auto baseMtimeSeconds = std::int64_t {1'700'000'000};
inline constexpr auto revisionMtimeStepSeconds = std::int64_t {60};
inline constexpr auto minimumSampleBytes = std::int64_t {44'100};
inline constexpr auto sampleByteRange = std::uint64_t {900'000};
inline constexpr auto revisionSizeStepBytes = std::int64_t {64};
inline constexpr auto pathReserveBytes = std::size_t {80};

struct MixSeed
{
    std::uint64_t domain = 0;
    std::uint64_t value = 0;
};

struct SplitMixCursor
{
    std::uint64_t state = 0;
};

std::uint64_t mixSplitMix64(const SplitMixCursor& cursor)
{
    auto mixed = cursor.state;
    mixed = (mixed ^ (mixed >> splitMixShiftA)) * splitMixMultiplierA;
    mixed = (mixed ^ (mixed >> splitMixShiftB)) * splitMixMultiplierB;
    return mixed ^ (mixed >> splitMixShiftC);
}

std::string formatHex256(const MixSeed& seed)
{
    auto output = std::string(hexStringLength, '0');
    auto state = seed.domain ^ (seed.value * splitMixIncrement);
    for (auto wordIndex = std::size_t {0}; wordIndex < hexWordCount; ++wordIndex)
    {
        state += splitMixIncrement;
        const auto word = mixSplitMix64({state});
        const auto wordOffset = wordIndex * hexDigitsPerWord;
        for (auto digit = std::size_t {0}; digit < hexDigitsPerWord; ++digit)
        {
            const auto shift = static_cast<unsigned>((hexDigitsPerWord - 1 - digit)
                                                     * bitsPerNibble);
            const auto nibble =
                static_cast<std::size_t>((word >> shift) & nibbleMask);
            output[wordOffset + digit] = hexAlphabet[nibble];
        }
    }
    return output;
}

std::optional<ClapEmbeddingRecord>
    buildClapRecord(const CatalogueRecordRequest& request)
{
    const auto offsetInBlock = request.index % sharedInputKeyBlockStride;
    const auto isSharedGroupMember = offsetInBlock < sharedInputKeyGroupSize;
    if (!isSharedGroupMember
        && (offsetInBlock % unembeddedOffsetStride) == unembeddedOffsetRemainder)
    {
        return std::nullopt;
    }

    auto record = ClapEmbeddingRecord {};
    if (isSharedGroupMember)
    {
        const auto blockIndex = request.index / sharedInputKeyBlockStride;
        record.inputKey = formatHex256({sharedInputKeyDomain, blockIndex});
    }
    else
    {
        record.inputKey = formatHex256({uniqueInputKeyDomain, request.index});
    }
    record.modelVersion = std::string {clapModelVersion};
    const auto vectorSeed =
        static_cast<std::uint64_t>(request.index)
        ^ (static_cast<std::uint64_t>(request.revision) * revisionHashSalt);
    record.storedVectorHash = formatHex256({vectorHashDomain, vectorSeed});
    return record;
}
} // namespace detail

std::vector<IndexedField<BenchCatalogueItem>> makeCatalogueIndexedFields()
{
    auto fields = std::vector<IndexedField<BenchCatalogueItem>> {};
    fields.push_back(
        indexedField(std::string {pathFieldName}, &BenchCatalogueItem::path));
    fields.push_back(indexedField<BenchCatalogueItem>(
        std::string {inputKeyFieldName},
        [](const BenchCatalogueItem& item) -> std::optional<std::string>
        {
            if (!item.clap || item.clap->inputKey.empty())
                return std::nullopt;
            return item.clap->inputKey;
        }));
    return fields;
}

std::string computeCatalogueItemIdForPath(const PathView& pathView)
{
    auto hash = detail::fnvOffsetBasis64;
    for (const auto character: pathView.path)
    {
        hash ^= static_cast<std::uint64_t>(static_cast<unsigned char>(character));
        hash *= detail::fnvPrime64;
    }
    const auto finalized = detail::mixSplitMix64({hash});
    return std::to_string(finalized);
}

std::string formatCatalogueItemPath(const CatalogueRecordRequest& request)
{
    const auto packIndex =
        (request.index / detail::itemsPerPack) % detail::packVarietyCount;
    const auto folderIndex =
        (request.index / detail::itemsPerFolder) % detail::foldersPerPack;

    auto path = std::string {};
    path.reserve(detail::pathReserveBytes);
    path += "/Users/library/AudioSamples/Pack_";
    path += std::to_string(packIndex);
    path += "/Folder_";
    path += std::to_string(folderIndex);
    path += "/Sample_";
    path += std::to_string(request.index);
    path += ".wav";
    return path;
}

GeneratedCatalogueRecord
    generateCatalogueRecord(const CatalogueRecordRequest& request)
{
    auto generated = GeneratedCatalogueRecord {};
    generated.item.path = formatCatalogueItemPath(request);
    generated.id = computeCatalogueItemIdForPath({generated.item.path});

    const auto indexAsInt64 = static_cast<std::int64_t>(request.index);
    const auto revisionAsInt64 = static_cast<std::int64_t>(request.revision);
    generated.item.mtime = detail::baseMtimeSeconds + indexAsInt64
                           + (revisionAsInt64 * detail::revisionMtimeStepSeconds);

    const auto sizeHash = detail::mixSplitMix64(
        {detail::fileSizeDomain ^ static_cast<std::uint64_t>(request.index)});
    generated.item.size =
        detail::minimumSampleBytes
        + static_cast<std::int64_t>(sizeHash % detail::sampleByteRange)
        + (revisionAsInt64 * detail::revisionSizeStepBytes);

    if ((request.index % 2) == 0)
        generated.item.sampleType = std::string {detail::oneShotSampleType};
    else
        generated.item.sampleType = std::string {detail::loopSampleType};

    generated.item.clap = detail::buildClapRecord(request);
    return generated;
}

std::size_t getSharedInputKeyBlockCount(const RecordCount& recordCount)
{
    if (recordCount.count < sharedInputKeyGroupSize)
        return 0;
    return ((recordCount.count - sharedInputKeyGroupSize)
            / sharedInputKeyBlockStride)
           + 1;
}

SharedInputKeyGroup buildSharedInputKeyGroup(const SharedGroupRequest& request)
{
    auto group = SharedInputKeyGroup {};
    group.inputKey =
        detail::formatHex256({detail::sharedInputKeyDomain, request.blockIndex});
    group.sortedExpectedIds.reserve(sharedInputKeyGroupSize);

    const auto baseIndex = request.blockIndex * sharedInputKeyBlockStride;
    for (auto member = std::size_t {0}; member < sharedInputKeyGroupSize; ++member)
    {
        const auto itemPath = formatCatalogueItemPath({baseIndex + member, 0});
        group.sortedExpectedIds.push_back(computeCatalogueItemIdForPath({itemPath}));
    }
    std::sort(group.sortedExpectedIds.begin(), group.sortedExpectedIds.end());
    return group;
}

JsonSizeSummary measureAverageSerializedJsonBytes(const RecordCount& sampleCount)
{
    auto summary = JsonSizeSummary {};
    if (sampleCount.count == 0)
        return summary;

    summary.sampleCount = sampleCount.count;
    summary.minimumBytes = std::numeric_limits<std::size_t>::max();
    auto totalBytes = std::size_t {0};
    for (auto index = std::size_t {0}; index < sampleCount.count; ++index)
    {
        const auto generated = generateCatalogueRecord({index, 0});
        const auto byteLength = Miro::toJSONString(generated.item).size();
        summary.minimumBytes = std::min(summary.minimumBytes, byteLength);
        summary.maximumBytes = std::max(summary.maximumBytes, byteLength);
        totalBytes += byteLength;
    }
    summary.averageBytes =
        static_cast<double>(totalBytes) / static_cast<double>(sampleCount.count);
    return summary;
}
} // namespace emberstore::catalogue_bench
