#pragma once

#include "CatalogueBenchMetrics.h"

#include <cstddef>
#include <optional>
#include <string>
#include <string_view>
#include <vector>

namespace emberstore::catalogue_bench
{
struct SeedProgressReport
{
    std::size_t recordCount = 0;
    SeedSummary summary;
};

struct ChildOutputText
{
    std::string_view text;
};

void printBenchmarkHeader(const BenchmarkReportHeader& header);
void printSeedProgress(const SeedProgressReport& progress);
void printSizeDetailedReport(const SizeBenchmarkMetrics& metrics);
void printSummaryTable(const std::vector<SizeBenchmarkMetrics>& allMetrics,
                       const BenchmarkReportHeader& header);

std::string encodeMetricsForChildOutput(const SizeBenchmarkMetrics& metrics);
std::optional<SizeBenchmarkMetrics>
    decodeMetricsFromChildOutput(const ChildOutputText& output);
} // namespace emberstore::catalogue_bench
