#include "CatalogueBenchRunner.h"

#include "ProcessMemory.h"

#include <eacp/Core/Utils/StdPath.h>

#include <algorithm>
#include <chrono>
#include <cstdio>
#include <string>
#include <system_error>
#include <vector>

namespace emberstore::catalogue_bench
{
namespace detail
{
using Clock = std::chrono::steady_clock;

inline constexpr auto seedBatchRecordCount = std::size_t {25'000};
inline constexpr auto timedBatchTrialCount = std::size_t {5};
inline constexpr auto keyLookupBatchSize = std::size_t {50};
inline constexpr auto keyLookupRepeatCount = std::size_t {25};
inline constexpr auto secondaryLookupRepeatCount = std::size_t {100};
inline constexpr auto deadHistoryFractionDivisor = std::size_t {4};
inline constexpr auto keyLookupStepPrime = std::size_t {7'919};
inline constexpr auto secondaryLookupStepPrime = std::size_t {1'009};
inline constexpr auto batchCommitRevision = std::size_t {1};
inline constexpr auto deadHistoryRevision = std::size_t {2};
inline constexpr auto millisecondsPerSecond = 1'000.0;
inline constexpr auto medianEvenAverageFactor = 0.5;

struct Stopwatch
{
    Clock::time_point startedAt = Clock::now();

    double getElapsedMilliseconds() const
    {
        const auto elapsed =
            std::chrono::duration<double> {Clock::now() - startedAt};
        return elapsed.count() * millisecondsPerSecond;
    }

    double getElapsedSeconds() const
    {
        const auto elapsed =
            std::chrono::duration<double> {Clock::now() - startedAt};
        return elapsed.count();
    }
};

struct RecordRangeSpec
{
    std::size_t startIndex = 0;
    std::size_t recordCount = 0;
    std::size_t totalCollectionCount = 0;
    std::size_t revision = 0;
};

struct KeyBatchSpec
{
    std::size_t repeatIndex = 0;
    std::size_t totalCollectionCount = 0;
};

double calculateMedianMilliseconds(std::vector<double> samples)
{
    if (samples.empty())
        return 0.0;
    std::sort(samples.begin(), samples.end());
    const auto midpoint = samples.size() / 2;
    if ((samples.size() % 2) == 1)
        return samples[midpoint];
    return (samples[midpoint - 1] + samples[midpoint]) * medianEvenAverageFactor;
}

std::int64_t getFileSizeBytesOrZero(const eacp::FilePath& path)
{
    auto error = std::error_code {};
    const auto bytes = std::filesystem::file_size(eacp::toStdPath(path), error);
    if (error)
        return 0;
    return static_cast<std::int64_t>(bytes);
}

MemoryMetricPair captureMemoryPair(SizeBenchmarkMetrics& metrics)
{
    const auto snapshot = captureCurrentProcessMemory();
    if (!snapshot)
        return {};
    metrics.hasMemoryMetrics = true;
    return MemoryMetricPair {
        static_cast<std::int64_t>(snapshot->residentBytes),
        static_cast<std::int64_t>(snapshot->footprintOrPrivateBytes),
    };
}

void stageRecordRange(Collection<BenchCatalogueItem>& collection,
                      const RecordRangeSpec& range)
{
    for (auto offset = std::size_t {0}; offset < range.recordCount; ++offset)
    {
        const auto wrappedIndex =
            (range.startIndex + offset) % range.totalCollectionCount;
        const auto record = generateCatalogueRecord({wrappedIndex, range.revision});
        collection.set(record.id, record.item);
    }
}

std::vector<std::string> buildSpreadKeyBatch(const KeyBatchSpec& spec)
{
    auto keys = std::vector<std::string> {};
    keys.reserve(keyLookupBatchSize);
    const auto stride =
        std::max<std::size_t>(1, spec.totalCollectionCount / keyLookupBatchSize);
    const auto base =
        (spec.repeatIndex * keyLookupStepPrime) % spec.totalCollectionCount;
    for (auto slot = std::size_t {0}; slot < keyLookupBatchSize; ++slot)
    {
        const auto index = (base + (slot * stride)) % spec.totalCollectionCount;
        const auto itemPath = formatCatalogueItemPath({index, 0});
        keys.push_back(computeCatalogueItemIdForPath({itemPath}));
    }
    return keys;
}

bool measureFiftyKeyLookups(Collection<BenchCatalogueItem>& collection,
                            const RecordCount& recordCount,
                            SizeBenchmarkMetrics& metrics)
{
    auto batchedSamples = std::vector<double> {};
    auto sequentialSamples = std::vector<double> {};
    batchedSamples.reserve(keyLookupRepeatCount);
    sequentialSamples.reserve(keyLookupRepeatCount);

    for (auto repeat = std::size_t {0}; repeat < keyLookupRepeatCount; ++repeat)
    {
        const auto keys = buildSpreadKeyBatch({repeat, recordCount.count});
        const auto batchedWatch = Stopwatch {};
        const auto batchedHits = collection.getMany(keys);
        batchedSamples.push_back(batchedWatch.getElapsedMilliseconds());
        if (batchedHits.size() != keys.size())
        {
            std::fprintf(stderr,
                         "CatalogueBench: getMany returned %zu of %zu keys\n",
                         batchedHits.size(),
                         keys.size());
            return false;
        }

        const auto sequentialWatch = Stopwatch {};
        auto sequentialHitCount = std::size_t {0};
        for (const auto& key: keys)
        {
            if (collection.get(key).has_value())
                ++sequentialHitCount;
        }
        sequentialSamples.push_back(sequentialWatch.getElapsedMilliseconds());
        if (sequentialHitCount != keys.size())
        {
            std::fprintf(stderr,
                         "CatalogueBench: sequential get returned %zu of %zu keys\n",
                         sequentialHitCount,
                         keys.size());
            return false;
        }
    }

    metrics.fiftyKeyLookupsBatchedMs =
        calculateMedianMilliseconds(std::move(batchedSamples));
    metrics.fiftyKeyLookupsSequentialMs =
        calculateMedianMilliseconds(std::move(sequentialSamples));
    return true;
}

struct PathLookupExpectation
{
    std::string expectedId;
    std::string expectedPath;
};

bool doesSinglePathMatch(
    const std::vector<std::pair<std::string, BenchCatalogueItem>>& matches,
    const PathLookupExpectation& expected)
{
    if (matches.size() != 1)
        return false;
    if (matches.front().first != expected.expectedId)
        return false;
    return matches.front().second.path == expected.expectedPath;
}

bool doesLoadedItemMatchRecord(const std::optional<BenchCatalogueItem>& loaded,
                               const BenchCatalogueItem& expected)
{
    if (!loaded)
        return false;
    if (loaded->path != expected.path)
        return false;
    return loaded->mtime == expected.mtime;
}

bool measurePathLookups(Collection<BenchCatalogueItem>& collection,
                        const RecordCount& recordCount,
                        SizeBenchmarkMetrics& metrics)
{
    auto samples = std::vector<double> {};
    samples.reserve(secondaryLookupRepeatCount);
    const auto stride =
        std::max<std::size_t>(1, recordCount.count / secondaryLookupRepeatCount);

    for (auto repeat = std::size_t {0}; repeat < secondaryLookupRepeatCount;
         ++repeat)
    {
        const auto index =
            ((repeat * stride) + secondaryLookupStepPrime) % recordCount.count;
        const auto targetPath = formatCatalogueItemPath({index, 0});
        const auto expectedId = computeCatalogueItemIdForPath({targetPath});

        const auto watch = Stopwatch {};
        const auto matches =
            collection.findEntriesByField(pathFieldName, targetPath);
        samples.push_back(watch.getElapsedMilliseconds());

        if (!doesSinglePathMatch(matches, {expectedId, targetPath}))
        {
            std::fprintf(stderr,
                         "CatalogueBench: path lookup failed for index %zu "
                         "(matches=%zu)\n",
                         index,
                         matches.size());
            return false;
        }
    }

    metrics.singlePathLookupMs = calculateMedianMilliseconds(std::move(samples));
    return true;
}

bool measureSharedInputKeyLookups(Collection<BenchCatalogueItem>& collection,
                                  const RecordCount& recordCount,
                                  SizeBenchmarkMetrics& metrics)
{
    const auto blockCount = getSharedInputKeyBlockCount(recordCount);
    if (blockCount == 0)
    {
        std::fprintf(stderr, "CatalogueBench: no shared inputKey block available\n");
        return false;
    }

    auto samples = std::vector<double> {};
    samples.reserve(secondaryLookupRepeatCount);
    const auto blockStride =
        std::max<std::size_t>(1, blockCount / secondaryLookupRepeatCount);

    for (auto repeat = std::size_t {0}; repeat < secondaryLookupRepeatCount;
         ++repeat)
    {
        const auto blockIndex = (repeat * blockStride) % blockCount;
        const auto group = buildSharedInputKeyGroup({blockIndex});

        const auto watch = Stopwatch {};
        const auto keys =
            collection.findKeysByField(inputKeyFieldName, group.inputKey);
        samples.push_back(watch.getElapsedMilliseconds());

        if (keys != group.sortedExpectedIds)
        {
            std::fprintf(stderr,
                         "CatalogueBench: shared inputKey lookup mismatch for block "
                         "%zu (got %zu keys, expected %zu)\n",
                         blockIndex,
                         keys.size(),
                         group.sortedExpectedIds.size());
            return false;
        }
    }

    metrics.singleSharedInputKeyLookupMs =
        calculateMedianMilliseconds(std::move(samples));
    return true;
}

bool verifyStreamingScan(Collection<BenchCatalogueItem>& collection,
                         const RecordCount& recordCount,
                         SizeBenchmarkMetrics& metrics)
{
    const auto blockIndex = getSharedInputKeyBlockCount(recordCount) / 2;
    const auto expectedGroup = buildSharedInputKeyGroup({blockIndex});
    const auto indexedKeys =
        collection.findKeysByField(inputKeyFieldName, expectedGroup.inputKey);
    if (indexedKeys != expectedGroup.sortedExpectedIds)
    {
        std::fprintf(stderr,
                     "CatalogueBench: pre-scan inputKey verification failed\n");
        return false;
    }

    auto visitedCount = std::size_t {0};
    auto streamedSharedKeys = std::vector<std::string> {};
    const auto scanWatch = Stopwatch {};
    collection.forEachDocument(
        [&](const std::string& id, const BenchCatalogueItem& item)
        {
            ++visitedCount;
            if (item.clap && item.clap->inputKey == expectedGroup.inputKey)
                streamedSharedKeys.push_back(id);
        });
    metrics.streamingScanMs = scanWatch.getElapsedMilliseconds();
    metrics.streamingScanVisitedCount = static_cast<std::int64_t>(visitedCount);
    metrics.memoryAfterStreamingScan = captureMemoryPair(metrics);

    std::sort(streamedSharedKeys.begin(), streamedSharedKeys.end());
    if (visitedCount != recordCount.count || streamedSharedKeys != indexedKeys)
    {
        std::fprintf(stderr,
                     "CatalogueBench: forEachDocument mismatch (visited=%zu "
                     "expected=%zu sharedKeys=%zu)\n",
                     visitedCount,
                     recordCount.count,
                     streamedSharedKeys.size());
        return false;
    }
    return true;
}

bool measureOpenAndReadPhase(const SeededMeasurementRequest& request,
                             SizeBenchmarkMetrics& metrics)
{
    metrics.memoryBeforeOpen = captureMemoryPair(metrics);
    const auto firstTarget = generateCatalogueRecord({request.recordCount / 2, 0});

    const auto openWatch = Stopwatch {};
    auto database = Database {
        request.directory.string(), Durability::Atomic, Storage::AppendOnlyLog};
    auto collection = database.collection<BenchCatalogueItem>(
        catalogueCollectionName, makeCatalogueIndexedFields());
    const auto firstHit = collection.get(firstTarget.id);
    metrics.openToFirstLookupMs = openWatch.getElapsedMilliseconds();

    if (!doesLoadedItemMatchRecord(firstHit, firstTarget.item))
    {
        std::fprintf(stderr, "CatalogueBench: first lookup after open failed\n");
        return false;
    }

    const auto count = RecordCount {request.recordCount};
    if (!measureFiftyKeyLookups(collection, count, metrics))
        return false;
    if (!measurePathLookups(collection, count, metrics))
        return false;
    if (!measureSharedInputKeyLookups(collection, count, metrics))
        return false;

    metrics.memoryWithCollectionOpen = captureMemoryPair(metrics);
    return verifyStreamingScan(collection, count, metrics);
}

bool measureThousandRecordBatches(TransactionalDatabase& database,
                                  Collection<BenchCatalogueItem>& collection,
                                  const SeededMeasurementRequest& request,
                                  SizeBenchmarkMetrics& metrics)
{
    auto samples = std::vector<double> {};
    samples.reserve(timedBatchTrialCount);

    for (auto trial = std::size_t {0}; trial < timedBatchTrialCount; ++trial)
    {
        stageRecordRange(collection,
                         {trial * timedBatchRecordCount,
                          timedBatchRecordCount,
                          request.recordCount,
                          batchCommitRevision});
        const auto commitWatch = Stopwatch {};
        const auto committed = database.commit();
        samples.push_back(commitWatch.getElapsedMilliseconds());
        if (!committed)
        {
            std::fprintf(stderr,
                         "CatalogueBench: 1,000-record batch commit %zu failed\n",
                         trial);
            return false;
        }
    }

    metrics.thousandRecordBatchCommitMs =
        calculateMedianMilliseconds(std::move(samples));
    if (request.emptyBatchCommitMs > 0.0)
    {
        metrics.batchCommitRatioToEmpty =
            metrics.thousandRecordBatchCommitMs / request.emptyBatchCommitMs;
    }
    return true;
}

bool overwriteDeadHistoryBeforeCompaction(TransactionalDatabase& database,
                                          Collection<BenchCatalogueItem>& collection,
                                          const RecordCount& recordCount,
                                          SizeBenchmarkMetrics& metrics)
{
    const auto alreadyOverwritten = timedBatchTrialCount * timedBatchRecordCount;
    const auto targetDeadRecords = recordCount.count / deadHistoryFractionDivisor;
    auto extraDeadRecords = std::size_t {0};
    if (targetDeadRecords > alreadyOverwritten)
        extraDeadRecords = targetDeadRecords - alreadyOverwritten;

    auto written = std::size_t {0};
    while (written < extraDeadRecords)
    {
        const auto batchSize =
            std::min(seedBatchRecordCount, extraDeadRecords - written);
        stageRecordRange(collection,
                         {alreadyOverwritten + written,
                          batchSize,
                          recordCount.count,
                          deadHistoryRevision});
        if (!database.commit())
        {
            std::fprintf(stderr, "CatalogueBench: dead-history overwrite failed\n");
            return false;
        }
        written += batchSize;
    }

    const auto totalDeadRecords = alreadyOverwritten + extraDeadRecords;
    metrics.deadRecordsAddedBeforeCompaction =
        static_cast<std::int64_t>(totalDeadRecords);
    return true;
}

bool verifyPostCompactionLookups(Collection<BenchCatalogueItem>& collection,
                                 const RecordCount& recordCount)
{
    const auto liveCount = collection.size();
    if (liveCount != recordCount.count)
    {
        std::fprintf(stderr,
                     "CatalogueBench: post-compaction size mismatch (%zu vs %zu)\n",
                     liveCount,
                     recordCount.count);
        return false;
    }

    const auto updatedFirst = generateCatalogueRecord({0, batchCommitRevision});
    const auto updatedHit = collection.get(updatedFirst.id);
    if (!updatedHit || updatedHit->mtime != updatedFirst.item.mtime)
    {
        std::fprintf(
            stderr,
            "CatalogueBench: updated key verification after compact failed\n");
        return false;
    }

    const auto untouchedLast = generateCatalogueRecord({recordCount.count - 1, 0});
    const auto pathHits =
        collection.findEntriesByField(pathFieldName, untouchedLast.item.path);
    if (pathHits.size() != 1 || pathHits.front().first != untouchedLast.id)
    {
        std::fprintf(stderr, "CatalogueBench: path lookup after compact failed\n");
        return false;
    }

    const auto blockIndex = getSharedInputKeyBlockCount(recordCount) / 2;
    const auto group = buildSharedInputKeyGroup({blockIndex});
    const auto sharedHits =
        collection.findKeysByField(inputKeyFieldName, group.inputKey);
    if (sharedHits != group.sortedExpectedIds)
    {
        std::fprintf(
            stderr, "CatalogueBench: shared inputKey lookup after compact failed\n");
        return false;
    }
    return true;
}

bool measureCompactionAndVerify(Collection<BenchCatalogueItem>& collection,
                                const RecordCount& recordCount,
                                SizeBenchmarkMetrics& metrics)
{
    metrics.logBytesBeforeCompaction = getFileSizeBytesOrZero(collection.filePath());
    if (const auto indexPath = collection.indexFilePath())
        metrics.indexBytesBeforeCompaction = getFileSizeBytesOrZero(*indexPath);

    const auto compactWatch = Stopwatch {};
    const auto compacted = collection.compact();
    metrics.compactionMs = compactWatch.getElapsedMilliseconds();
    if (!compacted)
    {
        std::fprintf(stderr, "CatalogueBench: compaction returned false\n");
        return false;
    }

    metrics.logBytesAfterCompaction = getFileSizeBytesOrZero(collection.filePath());
    if (const auto indexPath = collection.indexFilePath())
        metrics.indexBytesAfterCompaction = getFileSizeBytesOrZero(*indexPath);

    if (metrics.logBytesAfterCompaction >= metrics.logBytesBeforeCompaction)
    {
        std::fprintf(stderr,
                     "CatalogueBench: compaction did not shrink log "
                     "(%lld -> %lld bytes)\n",
                     static_cast<long long>(metrics.logBytesBeforeCompaction),
                     static_cast<long long>(metrics.logBytesAfterCompaction));
        return false;
    }

    return verifyPostCompactionLookups(collection, recordCount);
}

bool measureBatchCommitAndCompactionPhase(const SeededMeasurementRequest& request,
                                          SizeBenchmarkMetrics& metrics)
{
    auto database = TransactionalDatabase {
        request.directory.string(), Durability::Atomic, Storage::AppendOnlyLog};
    auto& collection = database.collection<BenchCatalogueItem>(
        catalogueCollectionName, makeCatalogueIndexedFields());

    const auto warmTarget = generateCatalogueRecord({0, 0});
    if (!collection.get(warmTarget.id).has_value())
    {
        std::fprintf(stderr,
                     "CatalogueBench: warm lookup before batch commit failed\n");
        return false;
    }

    if (!measureThousandRecordBatches(database, collection, request, metrics))
        return false;
    const auto count = RecordCount {request.recordCount};
    if (!overwriteDeadHistoryBeforeCompaction(database, collection, count, metrics))
        return false;
    return measureCompactionAndVerify(collection, count, metrics);
}

bool deleteIndexAndVerifyRebuild(const SeededMeasurementRequest& request,
                                 SizeBenchmarkMetrics& metrics)
{
    const auto indexFile =
        request.directory / (std::string {catalogueCollectionName} + ".idx");
    auto error = std::error_code {};
    std::filesystem::remove(indexFile, error);
    if (std::filesystem::exists(indexFile, error))
    {
        std::fprintf(stderr,
                     "CatalogueBench: failed to remove index before rebuild\n");
        return false;
    }

    const auto rebuildWatch = Stopwatch {};
    auto reopenedDb = Database {
        request.directory.string(), Durability::Atomic, Storage::AppendOnlyLog};
    auto reopened = reopenedDb.collection<BenchCatalogueItem>(
        catalogueCollectionName, makeCatalogueIndexedFields());
    const auto count = RecordCount {request.recordCount};
    const auto verified = verifyPostCompactionLookups(reopened, count);
    metrics.deletedIndexRebuildMs = rebuildWatch.getElapsedMilliseconds();
    return verified;
}
} // namespace detail

ScratchDirectory::ScratchDirectory(const DirectoryTarget& target)
    : directoryPath(target.directory)
{
    auto error = std::error_code {};
    std::filesystem::remove_all(directoryPath, error);
    std::filesystem::create_directories(directoryPath, error);
}

ScratchDirectory::~ScratchDirectory()
{
    auto error = std::error_code {};
    std::filesystem::remove_all(directoryPath, error);
}

std::optional<double>
    measureEmptyCollectionBatchCommitMs(const DirectoryTarget& emptyRoot)
{
    auto samples = std::vector<double> {};
    samples.reserve(emptyBatchTrialCount);

    for (auto trial = std::size_t {0}; trial < emptyBatchTrialCount; ++trial)
    {
        const auto trialDir = ScratchDirectory {
            {emptyRoot.directory / ("trial-" + std::to_string(trial))}};
        auto database = TransactionalDatabase {
            trialDir.path().string(), Durability::Atomic, Storage::AppendOnlyLog};
        auto& collection = database.collection<BenchCatalogueItem>(
            catalogueCollectionName, makeCatalogueIndexedFields());

        detail::stageRecordRange(
            collection, {0, timedBatchRecordCount, timedBatchRecordCount, 0});
        const auto watch = detail::Stopwatch {};
        const auto committed = database.commit();
        samples.push_back(watch.getElapsedMilliseconds());
        if (!committed)
        {
            std::fprintf(stderr,
                         "CatalogueBench: empty-collection batch trial %zu failed\n",
                         trial);
            return std::nullopt;
        }
    }

    return detail::calculateMedianMilliseconds(std::move(samples));
}

std::optional<SeedSummary> seedCatalogueCollection(const SeedRequest& request)
{
    const auto watch = detail::Stopwatch {};
    auto logPath = eacp::FilePath {};
    auto indexPath = std::optional<eacp::FilePath> {};

    {
        auto database = TransactionalDatabase {
            request.directory.string(), Durability::Atomic, Storage::AppendOnlyLog};
        auto& collection = database.collection<BenchCatalogueItem>(
            catalogueCollectionName, makeCatalogueIndexedFields());

        auto seeded = std::size_t {0};
        while (seeded < request.recordCount)
        {
            const auto batchSize =
                std::min(detail::seedBatchRecordCount, request.recordCount - seeded);
            detail::stageRecordRange(collection,
                                     {seeded, batchSize, request.recordCount, 0});
            if (!database.commit())
            {
                std::fprintf(stderr,
                             "CatalogueBench: seed commit failed at offset %zu\n",
                             seeded);
                return std::nullopt;
            }
            seeded += batchSize;
        }

        if (!collection.flush())
        {
            std::fprintf(stderr, "CatalogueBench: flush after seed failed\n");
            return std::nullopt;
        }
        logPath = collection.filePath();
        indexPath = collection.indexFilePath();
    }

    auto summary = SeedSummary {};
    summary.elapsedSeconds = watch.getElapsedSeconds();
    summary.logBytes = detail::getFileSizeBytesOrZero(logPath);
    if (indexPath)
        summary.indexBytes = detail::getFileSizeBytesOrZero(*indexPath);
    return summary;
}

std::optional<SizeBenchmarkMetrics>
    runSeededMeasurementSuite(const SeededMeasurementRequest& request)
{
    auto metrics = SizeBenchmarkMetrics {};
    metrics.recordCount = static_cast<std::int64_t>(request.recordCount);

    if (!detail::measureOpenAndReadPhase(request, metrics))
        return std::nullopt;
    if (!detail::measureBatchCommitAndCompactionPhase(request, metrics))
        return std::nullopt;
    if (!detail::deleteIndexAndVerifyRebuild(request, metrics))
        return std::nullopt;
    return metrics;
}
} // namespace emberstore::catalogue_bench
