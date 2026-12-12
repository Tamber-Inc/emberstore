#pragma once

#include "CatalogueItemModel.h"

#include <Miro/Reflect.h>

#include <cstdint>

namespace emberstore::catalogue_bench
{
struct MemoryMetricPair
{
    std::int64_t residentBytes = 0;
    std::int64_t footprintOrPrivateBytes = 0;

    MIRO_REFLECT(residentBytes, footprintOrPrivateBytes)
};

struct SizeBenchmarkMetrics
{
    std::int64_t recordCount = 0;
    bool hasMemoryMetrics = false;
    MemoryMetricPair memoryBeforeOpen;
    MemoryMetricPair memoryWithCollectionOpen;
    MemoryMetricPair memoryAfterStreamingScan;
    double openToFirstLookupMs = 0.0;
    double fiftyKeyLookupsBatchedMs = 0.0;
    double fiftyKeyLookupsSequentialMs = 0.0;
    double singlePathLookupMs = 0.0;
    double singleSharedInputKeyLookupMs = 0.0;
    double streamingScanMs = 0.0;
    std::int64_t streamingScanVisitedCount = 0;
    double thousandRecordBatchCommitMs = 0.0;
    double batchCommitRatioToEmpty = 0.0;
    std::int64_t deadRecordsAddedBeforeCompaction = 0;
    double compactionMs = 0.0;
    std::int64_t logBytesBeforeCompaction = 0;
    std::int64_t indexBytesBeforeCompaction = 0;
    std::int64_t logBytesAfterCompaction = 0;
    std::int64_t indexBytesAfterCompaction = 0;
    double deletedIndexRebuildMs = 0.0;

    MIRO_REFLECT(recordCount,
                 hasMemoryMetrics,
                 memoryBeforeOpen,
                 memoryWithCollectionOpen,
                 memoryAfterStreamingScan,
                 openToFirstLookupMs,
                 fiftyKeyLookupsBatchedMs,
                 fiftyKeyLookupsSequentialMs,
                 singlePathLookupMs,
                 singleSharedInputKeyLookupMs,
                 streamingScanMs,
                 streamingScanVisitedCount,
                 thousandRecordBatchCommitMs,
                 batchCommitRatioToEmpty,
                 deadRecordsAddedBeforeCompaction,
                 compactionMs,
                 logBytesBeforeCompaction,
                 indexBytesBeforeCompaction,
                 logBytesAfterCompaction,
                 indexBytesAfterCompaction,
                 deletedIndexRebuildMs)
};

struct SeedSummary
{
    double elapsedSeconds = 0.0;
    std::int64_t logBytes = 0;
    std::int64_t indexBytes = 0;
};

struct BenchmarkReportHeader
{
    JsonSizeSummary jsonSizes;
    std::size_t emptyBatchTrialCount = 0;
    double emptyBatchCommitMs = 0.0;
};
} // namespace emberstore::catalogue_bench
