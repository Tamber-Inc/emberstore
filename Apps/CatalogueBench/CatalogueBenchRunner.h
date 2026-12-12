#pragma once

#include "CatalogueBenchMetrics.h"

#include <cstddef>
#include <filesystem>
#include <optional>

namespace emberstore::catalogue_bench
{
inline constexpr auto minimumBenchmarkRecordCount = std::size_t {1'000};
inline constexpr auto timedBatchRecordCount = std::size_t {1'000};
inline constexpr auto emptyBatchTrialCount = std::size_t {5};

struct DirectoryTarget
{
    std::filesystem::path directory;
};

struct SeedRequest
{
    std::filesystem::path directory;
    std::size_t recordCount = 0;
};

struct SeededMeasurementRequest
{
    std::filesystem::path directory;
    std::size_t recordCount = 0;
    double emptyBatchCommitMs = 0.0;
};

class ScratchDirectory
{
public:
    explicit ScratchDirectory(const DirectoryTarget& target);
    ~ScratchDirectory();

    ScratchDirectory(const ScratchDirectory&) = delete;
    ScratchDirectory& operator=(const ScratchDirectory&) = delete;

    const std::filesystem::path& path() const { return directoryPath; }

private:
    std::filesystem::path directoryPath;
};

std::optional<double>
    measureEmptyCollectionBatchCommitMs(const DirectoryTarget& emptyRoot);
std::optional<SeedSummary> seedCatalogueCollection(const SeedRequest& request);
std::optional<SizeBenchmarkMetrics>
    runSeededMeasurementSuite(const SeededMeasurementRequest& request);
} // namespace emberstore::catalogue_bench
