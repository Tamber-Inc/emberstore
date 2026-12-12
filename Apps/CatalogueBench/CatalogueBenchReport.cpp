#include "CatalogueBenchReport.h"

#include <Miro/Reflect.h>

#include <cstdio>
#include <functional>
#include <string>

namespace emberstore::catalogue_bench
{
namespace detail
{
inline constexpr auto bytesPerMebibyte = 1024.0 * 1024.0;
inline constexpr auto microsecondsPerMillisecond = 1'000.0;
inline constexpr auto millisecondsPerSecond = 1'000.0;
inline constexpr auto thousandsGroupDigits = std::size_t {3};
inline constexpr auto metricColumnWidth = 42;
inline constexpr auto valueColumnWidth = 22;
inline constexpr auto childResultPrefix = std::string_view {"BENCH_RESULT_JSON:"};
inline constexpr auto formattedBufferBytes = std::size_t {128};

struct ByteQuantity
{
    std::int64_t bytes = 0;
};

struct IntegerQuantity
{
    std::int64_t value = 0;
};

struct DeltaMemoryInput
{
    MemoryMetricPair before;
    MemoryMetricPair after;
};

struct SummaryRowSpec
{
    std::string_view label;
    std::function<std::string(const SizeBenchmarkMetrics&)> formatCell;
};

double convertBytesToMebibytes(const ByteQuantity& quantity)
{
    return static_cast<double>(quantity.bytes) / bytesPerMebibyte;
}

std::int64_t computeNonNegativeDelta(const IntegerQuantity& after,
                                     const IntegerQuantity& before)
{
    if (after.value <= before.value)
        return 0;
    return after.value - before.value;
}

std::string formatWithCommas(const IntegerQuantity& quantity)
{
    auto digits = std::to_string(quantity.value);
    if (digits.size() <= thousandsGroupDigits)
        return digits;

    auto formatted = std::string {};
    formatted.reserve(digits.size() + (digits.size() / thousandsGroupDigits));
    const auto leadingDigits = digits.size() % thousandsGroupDigits;
    for (auto index = std::size_t {0}; index < digits.size(); ++index)
    {
        if (index > 0 && ((index % thousandsGroupDigits) == leadingDigits))
            formatted.push_back(',');
        formatted.push_back(digits[index]);
    }
    return formatted;
}

std::string formatCompactMemoryCell(const DeltaMemoryInput& memory, bool useResident)
{
    const auto totalBytes = useResident ? memory.after.residentBytes
                                        : memory.after.footprintOrPrivateBytes;
    const auto beforeBytes = useResident ? memory.before.residentBytes
                                         : memory.before.footprintOrPrivateBytes;
    const auto deltaBytes = computeNonNegativeDelta({totalBytes}, {beforeBytes});

    auto buffer = std::string(formattedBufferBytes, '\0');
    const auto written = std::snprintf(buffer.data(),
                                       buffer.size(),
                                       "%.2f MiB (+%.2f)",
                                       convertBytesToMebibytes({totalBytes}),
                                       convertBytesToMebibytes({deltaBytes}));
    if (written <= 0)
        return {};
    buffer.resize(static_cast<std::size_t>(written));
    return buffer;
}

std::string formatMillisecondsCell(const SizeBenchmarkMetrics& metrics,
                                   double milliseconds)
{
    static_cast<void>(metrics);
    auto buffer = std::string(formattedBufferBytes, '\0');
    const auto written =
        std::snprintf(buffer.data(), buffer.size(), "%.3f ms", milliseconds);
    if (written <= 0)
        return {};
    buffer.resize(static_cast<std::size_t>(written));
    return buffer;
}

void printMemorySection(const SizeBenchmarkMetrics& metrics)
{
    if (!metrics.hasMemoryMetrics)
    {
        std::printf("  Process memory:                      unavailable\n");
        return;
    }

    const auto footprintDelta = computeNonNegativeDelta(
        {metrics.memoryWithCollectionOpen.footprintOrPrivateBytes},
        {metrics.memoryBeforeOpen.footprintOrPrivateBytes});
    const auto residentDelta =
        computeNonNegativeDelta({metrics.memoryWithCollectionOpen.residentBytes},
                                {metrics.memoryBeforeOpen.residentBytes});

    std::printf(
        "  Process memory before open:          %.2f MiB footprint/private "
        "(%.2f MiB resident RSS)\n",
        convertBytesToMebibytes({metrics.memoryBeforeOpen.footprintOrPrivateBytes}),
        convertBytesToMebibytes({metrics.memoryBeforeOpen.residentBytes}));
    std::printf(
        "  Process memory with collection open: %.2f MiB footprint/private "
        "(%.2f MiB resident RSS)\n",
        convertBytesToMebibytes(
            {metrics.memoryWithCollectionOpen.footprintOrPrivateBytes}),
        convertBytesToMebibytes({metrics.memoryWithCollectionOpen.residentBytes}));
    std::printf("  Collection memory delta:             +%.2f MiB footprint/private "
                "(+%.2f MiB resident RSS)\n",
                convertBytesToMebibytes({footprintDelta}),
                convertBytesToMebibytes({residentDelta}));
    std::printf(
        "  Process memory after streaming scan: %.2f MiB footprint/private "
        "(%.2f MiB resident RSS)\n",
        convertBytesToMebibytes(
            {metrics.memoryAfterStreamingScan.footprintOrPrivateBytes}),
        convertBytesToMebibytes({metrics.memoryAfterStreamingScan.residentBytes}));
}

void printSummaryRow(const SummaryRowSpec& row,
                     const std::vector<SizeBenchmarkMetrics>& allMetrics)
{
    std::printf("| %-*s |", metricColumnWidth, std::string {row.label}.c_str());
    for (const auto& metrics: allMetrics)
    {
        const auto cell = row.formatCell(metrics);
        std::printf(" %*s |", valueColumnWidth, cell.c_str());
    }
    std::printf("\n");
}

std::string formatBatchCommitSummaryCell(const SizeBenchmarkMetrics& metrics)
{
    auto buffer = std::string(formattedBufferBytes, '\0');
    const auto written = std::snprintf(buffer.data(),
                                       buffer.size(),
                                       "%.2f ms (%.2fx)",
                                       metrics.thousandRecordBatchCommitMs,
                                       metrics.batchCommitRatioToEmpty);
    if (written <= 0)
        return {};
    buffer.resize(static_cast<std::size_t>(written));
    return buffer;
}

std::string formatCompactionTimeSummaryCell(const SizeBenchmarkMetrics& metrics)
{
    auto buffer = std::string(formattedBufferBytes, '\0');
    const auto written = std::snprintf(buffer.data(),
                                       buffer.size(),
                                       "%.2f s",
                                       metrics.compactionMs / millisecondsPerSecond);
    if (written <= 0)
        return {};
    buffer.resize(static_cast<std::size_t>(written));
    return buffer;
}

std::string formatLogBeforeAfterSummaryCell(const SizeBenchmarkMetrics& metrics)
{
    auto buffer = std::string(formattedBufferBytes, '\0');
    const auto written =
        std::snprintf(buffer.data(),
                      buffer.size(),
                      "%.1f -> %.1f MiB",
                      convertBytesToMebibytes({metrics.logBytesBeforeCompaction}),
                      convertBytesToMebibytes({metrics.logBytesAfterCompaction}));
    if (written <= 0)
        return {};
    buffer.resize(static_cast<std::size_t>(written));
    return buffer;
}

std::string formatIndexAfterSummaryCell(const SizeBenchmarkMetrics& metrics)
{
    auto buffer = std::string(formattedBufferBytes, '\0');
    const auto written =
        std::snprintf(buffer.data(),
                      buffer.size(),
                      "%.1f MiB",
                      convertBytesToMebibytes({metrics.indexBytesAfterCompaction}));
    if (written <= 0)
        return {};
    buffer.resize(static_cast<std::size_t>(written));
    return buffer;
}

std::vector<SummaryRowSpec> buildSummaryRows()
{
    return {
        {"Process memory open (footprint/private)",
         [](const SizeBenchmarkMetrics& metrics)
         {
             return formatCompactMemoryCell(
                 {metrics.memoryBeforeOpen, metrics.memoryWithCollectionOpen},
                 false);
         }},
        {"Process memory open (resident RSS)",
         [](const SizeBenchmarkMetrics& metrics)
         {
             return formatCompactMemoryCell(
                 {metrics.memoryBeforeOpen, metrics.memoryWithCollectionOpen}, true);
         }},
        {"Open to first lookup",
         [](const SizeBenchmarkMetrics& metrics)
         { return formatMillisecondsCell(metrics, metrics.openToFirstLookupMs); }},
        {"50 key lookups (getMany)",
         [](const SizeBenchmarkMetrics& metrics)
         {
             return formatMillisecondsCell(metrics,
                                           metrics.fiftyKeyLookupsBatchedMs);
         }},
        {"50 key lookups (50 x get)",
         [](const SizeBenchmarkMetrics& metrics)
         {
             return formatMillisecondsCell(metrics,
                                           metrics.fiftyKeyLookupsSequentialMs);
         }},
        {"1 lookup by path",
         [](const SizeBenchmarkMetrics& metrics)
         { return formatMillisecondsCell(metrics, metrics.singlePathLookupMs); }},
        {"1 lookup by shared inputKey (4 hits)",
         [](const SizeBenchmarkMetrics& metrics)
         {
             return formatMillisecondsCell(metrics,
                                           metrics.singleSharedInputKeyLookupMs);
         }},
        {"1,000-record batch commit (vs empty)", formatBatchCommitSummaryCell},
        {"Compaction time", formatCompactionTimeSummaryCell},
        {"Log size before -> after compact", formatLogBeforeAfterSummaryCell},
        {"Index size after compact", formatIndexAfterSummaryCell},
    };
}
} // namespace detail

void printBenchmarkHeader(const BenchmarkReportHeader& header)
{
    std::printf("CatalogueBench — Audio Search Catalogue Benchmark "
                "(Storage::AppendOnlyLog, Durability::Atomic)\n");
    std::printf("Serialized item JSON size (sample of %zu): "
                "avg %.1f B (min %zu B, max %zu B)\n",
                header.jsonSizes.sampleCount,
                header.jsonSizes.averageBytes,
                header.jsonSizes.minimumBytes,
                header.jsonSizes.maximumBytes);
    std::printf("Empty-collection 1,000-record batch commit (median of %zu): "
                "%.2f ms\n\n",
                header.emptyBatchTrialCount,
                header.emptyBatchCommitMs);
    std::fflush(stdout);
}

void printSeedProgress(const SeedProgressReport& progress)
{
    const auto countLabel =
        detail::formatWithCommas({static_cast<std::int64_t>(progress.recordCount)});
    std::printf("[%s records] seeded in %.2f s (log %.2f MiB, idx %.2f MiB) "
                "— measuring in fresh child process...\n",
                countLabel.c_str(),
                progress.summary.elapsedSeconds,
                detail::convertBytesToMebibytes({progress.summary.logBytes}),
                detail::convertBytesToMebibytes({progress.summary.indexBytes}));
    std::fflush(stdout);
}

void printSizeDetailedReport(const SizeBenchmarkMetrics& metrics)
{
    const auto countLabel = detail::formatWithCommas({metrics.recordCount});
    const auto deadLabel =
        detail::formatWithCommas({metrics.deadRecordsAddedBeforeCompaction});
    const auto visitedLabel =
        detail::formatWithCommas({metrics.streamingScanVisitedCount});
    const auto logBytesReclaimed = detail::computeNonNegativeDelta(
        {metrics.logBytesBeforeCompaction}, {metrics.logBytesAfterCompaction});

    std::printf("=== %s records ===\n", countLabel.c_str());
    detail::printMemorySection(metrics);
    std::printf("  Open to first lookup answered:       %.3f ms\n",
                metrics.openToFirstLookupMs);
    std::printf("  50 key lookups (getMany):            %.3f ms\n",
                metrics.fiftyKeyLookupsBatchedMs);
    std::printf("  50 key lookups (50 x get):           %.3f ms\n",
                metrics.fiftyKeyLookupsSequentialMs);
    std::printf("  1 lookup by path:                    %.3f ms (%.1f us)\n",
                metrics.singlePathLookupMs,
                metrics.singlePathLookupMs * detail::microsecondsPerMillisecond);
    std::printf("  1 lookup by shared inputKey (4 ids): %.3f ms (%.1f us)\n",
                metrics.singleSharedInputKeyLookupMs,
                metrics.singleSharedInputKeyLookupMs
                    * detail::microsecondsPerMillisecond);
    std::printf("  Streaming scan (forEachDocument):    %.2f ms (%s records "
                "verified, shared-hash match ok)\n",
                metrics.streamingScanMs,
                visitedLabel.c_str());
    std::printf("  1,000-record batch commit:           %.2f ms (%.2fx vs empty "
                "collection)\n",
                metrics.thousandRecordBatchCommitMs,
                metrics.batchCommitRatioToEmpty);
    std::printf("  Compaction:                          %.2f ms (%.2f s, %s dead "
                "records)\n",
                metrics.compactionMs,
                metrics.compactionMs / detail::millisecondsPerSecond,
                deadLabel.c_str());
    std::printf("  Log size before / after compact:     %.2f MiB -> %.2f MiB "
                "(-%.2f MiB)\n",
                detail::convertBytesToMebibytes({metrics.logBytesBeforeCompaction}),
                detail::convertBytesToMebibytes({metrics.logBytesAfterCompaction}),
                detail::convertBytesToMebibytes({logBytesReclaimed}));
    std::printf(
        "  Index size before / after compact:   %.2f MiB -> %.2f MiB\n",
        detail::convertBytesToMebibytes({metrics.indexBytesBeforeCompaction}),
        detail::convertBytesToMebibytes({metrics.indexBytesAfterCompaction}));
    std::printf("  Rebuild after deleting .idx:         %.2f ms (%.2f s, records "
                "verified)\n\n",
                metrics.deletedIndexRebuildMs,
                metrics.deletedIndexRebuildMs / detail::millisecondsPerSecond);
    std::fflush(stdout);
}

void printSummaryTable(const std::vector<SizeBenchmarkMetrics>& allMetrics,
                       const BenchmarkReportHeader& header)
{
    if (allMetrics.empty())
        return;

    std::printf("Summary (empty-collection 1,000-record batch commit: %.2f ms)\n\n",
                header.emptyBatchCommitMs);
    std::printf("| %-*s |", detail::metricColumnWidth, "Metric");
    for (const auto& metrics: allMetrics)
    {
        const auto label = detail::formatWithCommas({metrics.recordCount});
        std::printf(" %*s |", detail::valueColumnWidth, label.c_str());
    }
    std::printf("\n| %s |",
                std::string(static_cast<std::size_t>(detail::metricColumnWidth), '-')
                    .c_str());
    for (auto column = std::size_t {0}; column < allMetrics.size(); ++column)
    {
        const auto ruleWidth =
            static_cast<std::size_t>(detail::valueColumnWidth - 1);
        std::printf(" %s: |", std::string(ruleWidth, '-').c_str());
    }
    std::printf("\n");

    for (const auto& row: detail::buildSummaryRows())
        detail::printSummaryRow(row, allMetrics);
    std::printf("\n");
    std::fflush(stdout);
}

std::string encodeMetricsForChildOutput(const SizeBenchmarkMetrics& metrics)
{
    return std::string {detail::childResultPrefix} + Miro::toJSONString(metrics)
           + "\n";
}

std::optional<SizeBenchmarkMetrics>
    decodeMetricsFromChildOutput(const ChildOutputText& output)
{
    const auto prefixPos = output.text.rfind(detail::childResultPrefix);
    if (prefixPos == std::string_view::npos)
        return std::nullopt;

    const auto jsonStart = prefixPos + detail::childResultPrefix.size();
    const auto lineEnd = output.text.find('\n', jsonStart);
    auto jsonSlice = output.text.substr(jsonStart);
    if (lineEnd != std::string_view::npos)
        jsonSlice = output.text.substr(jsonStart, lineEnd - jsonStart);
    while (!jsonSlice.empty() && jsonSlice.back() == '\r')
        jsonSlice.remove_suffix(1);

    try
    {
        return Miro::createFromJSONString<SizeBenchmarkMetrics>(
            std::string {jsonSlice});
    }
    catch (...)
    {
        return std::nullopt;
    }
}
} // namespace emberstore::catalogue_bench
