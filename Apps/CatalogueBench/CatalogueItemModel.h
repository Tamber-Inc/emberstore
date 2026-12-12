#pragma once

#include <emberstore/Emberstore.h>

#include <cstddef>
#include <cstdint>
#include <optional>
#include <string>
#include <string_view>
#include <vector>

namespace emberstore::catalogue_bench
{
inline constexpr auto catalogueCollectionName = std::string_view {"catalogue"};
inline constexpr auto pathFieldName = std::string_view {"path"};
inline constexpr auto inputKeyFieldName = std::string_view {"inputKey"};
inline constexpr auto sharedInputKeyGroupSize = std::size_t {4};
inline constexpr auto sharedInputKeyBlockStride = std::size_t {100};

struct ClapEmbeddingRecord
{
    std::string inputKey;
    std::string modelVersion;
    std::string storedVectorHash;

    MIRO_REFLECT(inputKey, modelVersion, storedVectorHash)
};

struct BenchCatalogueItem
{
    std::string path;
    std::int64_t mtime = 0;
    std::int64_t size = 0;
    std::string sampleType;
    std::optional<ClapEmbeddingRecord> clap;

    MIRO_REFLECT(path, mtime, size, sampleType, clap)
};

struct RecordCount
{
    std::size_t count = 0;
};

struct CatalogueRecordRequest
{
    std::size_t index = 0;
    std::size_t revision = 0;
};

struct GeneratedCatalogueRecord
{
    std::string id;
    BenchCatalogueItem item;
};

struct SharedGroupRequest
{
    std::size_t blockIndex = 0;
};

struct SharedInputKeyGroup
{
    std::string inputKey;
    std::vector<std::string> sortedExpectedIds;
};

struct JsonSizeSummary
{
    std::size_t sampleCount = 0;
    std::size_t minimumBytes = 0;
    std::size_t maximumBytes = 0;
    double averageBytes = 0.0;
};

struct PathView
{
    std::string_view path;
};

std::vector<IndexedField<BenchCatalogueItem>> makeCatalogueIndexedFields();
std::string computeCatalogueItemIdForPath(const PathView& pathView);
std::string formatCatalogueItemPath(const CatalogueRecordRequest& request);
GeneratedCatalogueRecord
    generateCatalogueRecord(const CatalogueRecordRequest& request);
std::size_t getSharedInputKeyBlockCount(const RecordCount& recordCount);
SharedInputKeyGroup buildSharedInputKeyGroup(const SharedGroupRequest& request);
JsonSizeSummary measureAverageSerializedJsonBytes(const RecordCount& sampleCount);
} // namespace emberstore::catalogue_bench
