// LogBench times a collection kept as one JSON file against the same collection
// kept as an append-only log, with SQLite in WAL mode beside them, at several
// collection sizes. Every number is the median of repeated runs, in
// microseconds.
//
//   LogBench <data directory>
//
// The data directory decides the medium: a sync on tmpfs costs nothing, so
// point it at a real disk to see what a sync costs.

#include "LogBenchTypes.h"
#include "SqliteBench.h"

#include <emberstore/Emberstore.h>

#include <algorithm>
#include <cstdio>
#include <random>
#include <vector>

namespace log_bench
{
namespace
{
using namespace emberstore;
namespace fs = std::filesystem;

// A whole file is read again whole however much changed, so one write times it.
constexpr auto writesBeforeWholeFileReload = 1;

// One whole-file rewrite of 100,000 rows takes a few hundred milliseconds, so
// the big collections get fewer repeats.
constexpr auto wholeFileRepeatBudget = 200'000;
constexpr auto fewestWholeFileRepeats = 3;

constexpr auto nameVariety = 100'000u;
constexpr auto scoreVariety = 1'000'000u;
constexpr auto tagVariety = 16u;
constexpr auto rowSeed = 0xABCDEFu;

constexpr auto microsecondsPerSecond = 1'000'000.0;
constexpr auto labelColumnWidth = 45;
constexpr auto numberColumnWidth = 12;
constexpr auto cellPadding = 2;

struct RowCountSpec
{
    int count = 0;
};

struct CollectionSizeSpec
{
    int size = 1;
};

struct SingleUpdateRun
{
    Storage storage = Storage::WholeFile;
    Durability durability = Durability::Atomic;
    int repeatCount = 0;
};

struct CatchUpRun
{
    Storage storage = Storage::WholeFile;
    int writeCount = 0;
};

struct ColumnWidthSpec
{
    int width = 0;
};

struct Measurement
{
    std::string label;
    std::function<double(const BenchmarkDataset&)> run;
};

double computeMedian(std::vector<double> samples)
{
    std::sort(samples.begin(), samples.end());
    return samples[samples.size() / 2];
}

Rows makeRows(const RowCountSpec& spec)
{
    // NOLINTNEXTLINE(cert-msc51-cpp): fixed seed keeps rows identical on every run
    auto random = std::mt19937 {rowSeed};
    auto rows = Rows {};
    for (auto index = 0; index < spec.count; ++index)
    {
        rows.emplace(makeRowId({index}),
                     Row {"name-" + std::to_string(random() % nameVariety),
                          static_cast<int>(random() % scoreVariety),
                          "tag-" + std::to_string(random() % tagVariety)});
    }
    return rows;
}

Database openDatabase(const ScratchDirectory& directory,
                      Storage storage,
                      Durability durability = Durability::Atomic)
{
    return Database {directory.str(), durability, storage};
}

void seedCollection(const ScratchDirectory& directory,
                    Storage storage,
                    const Rows& rows)
{
    auto database =
        TransactionalDatabase {directory.str(), Durability::Atomic, storage};
    auto& collection = database.collection<Row>(collectionName);
    for (const auto& [id, row]: rows)
        collection.set(id, row);
    database.commit();
}

int getWholeFileRepeatCount(const CollectionSizeSpec& spec)
{
    return std::max(fewestWholeFileRepeats, wholeFileRepeatBudget / spec.size);
}

double timeSingleUpdates(const BenchmarkDataset& dataset, const SingleUpdateRun& run)
{
    const auto directory = ScratchDirectory {dataset.root};
    seedCollection(directory, run.storage, *dataset.rows);
    auto collection = openDatabase(directory, run.storage, run.durability)
                          .collection<Row>(collectionName);
    collection.size();

    const auto collectionSize = static_cast<int>(dataset.rows->size());
    return getMedianMicroseconds(
        {run.repeatCount,
         [&](const RepeatIndex& repeat)
         {
             const auto target =
                 pickExistingRowIndex({repeat.value, collectionSize});
             collection.set(makeRowId(target), makeUpdatedRow(repeat));
         }});
}

double timeBatches(const BenchmarkDataset& dataset, Storage storage)
{
    const auto directory = ScratchDirectory {dataset.root};
    seedCollection(directory, storage, *dataset.rows);
    auto database =
        TransactionalDatabase {directory.str(), Durability::Atomic, storage};
    auto& collection = database.collection<Row>(collectionName);
    collection.size();

    const auto collectionSize = static_cast<int>(dataset.rows->size());
    return getMedianMicroseconds(
        {batchRepeatCount,
         [&](const RepeatIndex& repeat)
         {
             for (auto operation = 0; operation < batchOperationCount; ++operation)
             {
                 const auto step = repeat.value * batchOperationCount + operation;
                 const auto target = pickExistingRowIndex({step, collectionSize});
                 collection.set(makeRowId(target), makeUpdatedRow({step}));
             }
             database.commit();
         }});
}

double timeColdOpen(const BenchmarkDataset& dataset, Storage storage)
{
    const auto directory = ScratchDirectory {dataset.root};
    seedCollection(directory, storage, *dataset.rows);
    return getMedianMicroseconds(
        {coldOpenRepeatCount,
         [&](const RepeatIndex&)
         {
             auto collection =
                 openDatabase(directory, storage).collection<Row>(collectionName);
             collection.size();
         }});
}

// The reader is open and current; another instance then writes
// writeCount single updates, and the reader's next read is timed.
double timeCatchUp(const BenchmarkDataset& dataset, const CatchUpRun& run)
{
    const auto directory = ScratchDirectory {dataset.root};
    seedCollection(directory, run.storage, *dataset.rows);
    auto reader =
        openDatabase(directory, run.storage).collection<Row>(collectionName);
    auto writer =
        openDatabase(directory, run.storage).collection<Row>(collectionName);
    reader.size();

    const auto collectionSize = static_cast<int>(dataset.rows->size());
    auto samples = std::vector<double> {};
    for (auto repeat = 0; repeat < catchUpRepeatCount; ++repeat)
    {
        for (auto line = 0; line < run.writeCount; ++line)
        {
            const auto step = repeat * run.writeCount + line;
            const auto target = pickExistingRowIndex({step, collectionSize});
            writer.set(makeRowId(target), makeUpdatedRow({step}));
        }
        const auto start = Clock::now();
        reader.size();
        samples.push_back(getMicrosecondsSince(start));
    }
    return computeMedian(std::move(samples));
}

std::vector<Measurement> listUpdateMeasurements()
{
    return {
        {"JSON file: one update",
         [](const BenchmarkDataset& dataset)
         {
             const auto repeatCount =
                 getWholeFileRepeatCount({static_cast<int>(dataset.rows->size())});
             return timeSingleUpdates(
                 dataset, {Storage::WholeFile, Durability::Atomic, repeatCount});
         }},
        {"log, no sync: one update",
         [](const BenchmarkDataset& dataset)
         {
             return timeSingleUpdates(
                 dataset,
                 {Storage::AppendOnlyLog, Durability::Atomic, appendRepeatCount});
         }},
        {"log, sync every write: one update",
         [](const BenchmarkDataset& dataset)
         {
             return timeSingleUpdates(
                 dataset,
                 {Storage::AppendOnlyLog, Durability::Durable, syncedRepeatCount});
         }},
        {"SQLite WAL NORMAL: one update",
         [](const BenchmarkDataset& dataset)
         {
             return timeSqliteSingleUpdates(dataset,
                                            {SqliteSync::Normal, appendRepeatCount});
         }},
        {"SQLite WAL FULL: one update",
         [](const BenchmarkDataset& dataset)
         {
             return timeSqliteSingleUpdates(dataset,
                                            {SqliteSync::Full, syncedRepeatCount});
         }},
    };
}

std::vector<Measurement> listBatchMeasurements()
{
    return {
        {"JSON file: 50-update batch",
         [](const BenchmarkDataset& dataset)
         { return timeBatches(dataset, Storage::WholeFile); }},
        {"log, no sync: 50-update batch",
         [](const BenchmarkDataset& dataset)
         { return timeBatches(dataset, Storage::AppendOnlyLog); }},
        {"SQLite WAL NORMAL: 50-update transaction",
         [](const BenchmarkDataset& dataset) { return timeSqliteBatches(dataset); }},
    };
}

std::vector<Measurement> listReadMeasurements()
{
    return {
        {"JSON file: cold open",
         [](const BenchmarkDataset& dataset)
         { return timeColdOpen(dataset, Storage::WholeFile); }},
        {"log: cold open",
         [](const BenchmarkDataset& dataset)
         { return timeColdOpen(dataset, Storage::AppendOnlyLog); }},
        {"SQLite: cold open, read every row",
         [](const BenchmarkDataset& dataset)
         { return timeSqliteColdOpen(dataset); }},
        {"JSON file: reader reloads after any write",
         [](const BenchmarkDataset& dataset)
         {
             return timeCatchUp(dataset,
                                {Storage::WholeFile, writesBeforeWholeFileReload});
         }},
        {"log: reader catches up on 1,000 lines",
         [](const BenchmarkDataset& dataset)
         {
             return timeCatchUp(dataset, {Storage::AppendOnlyLog, catchUpLineCount});
         }},
    };
}

std::vector<Measurement> listAllMeasurements()
{
    auto measurements = listUpdateMeasurements();
    for (auto& measurement: listBatchMeasurements())
        measurements.push_back(std::move(measurement));
    for (auto& measurement: listReadMeasurements())
        measurements.push_back(std::move(measurement));
    return measurements;
}

std::string makeRule(const ColumnWidthSpec& spec)
{
    return std::string(static_cast<std::size_t>(spec.width + cellPadding), '-');
}

void printHeaderRow()
{
    std::printf("| %-*s |", labelColumnWidth, "median microseconds");
    for (const auto size: collectionSizes)
        std::printf(" %*d |", numberColumnWidth, size);
    std::printf("\n|%s|", makeRule({labelColumnWidth}).c_str());
    for (auto column = std::size_t {0}; column < collectionSizes.size(); ++column)
        std::printf("%s|", makeRule({numberColumnWidth}).c_str());
    std::printf("\n");
}

void runBenchmarkTable(const fs::path& dataRoot)
{
    auto rowsBySize = std::vector<Rows> {};
    for (const auto size: collectionSizes)
        rowsBySize.push_back(makeRows({size}));

    const auto measurements = listAllMeasurements();
    printHeaderRow();
    for (const auto& measurement: measurements)
    {
        std::printf("| %-*s |", labelColumnWidth, measurement.label.c_str());
        for (const auto& rows: rowsBySize)
        {
            const auto median = measurement.run({dataRoot / "run", &rows});
            std::printf(" %*.1f |", numberColumnWidth, median);
            std::fflush(stdout);
        }
        std::printf("\n");
    }
}
} // namespace

double getMicrosecondsSince(Clock::time_point start)
{
    const auto elapsed = std::chrono::duration<double> {Clock::now() - start};
    return elapsed.count() * microsecondsPerSecond;
}

double getMedianMicroseconds(const TimingLoopSpec& spec)
{
    auto samples = std::vector<double> {};
    for (auto repeat = 0; repeat < spec.repeatCount; ++repeat)
    {
        const auto start = Clock::now();
        spec.run({repeat});
        samples.push_back(getMicrosecondsSince(start));
    }
    return computeMedian(std::move(samples));
}

std::string makeRowId(const RowIndex& index)
{
    return "row-" + std::to_string(index.value);
}

Row makeUpdatedRow(const RepeatIndex& repeat)
{
    return Row {"updated", repeat.value, "tag-updated"};
}

RowIndex pickExistingRowIndex(const ExistingRowLookup& lookup)
{
    return RowIndex {lookup.repeat % lookup.collectionSize};
}
} // namespace log_bench

int main(int argc, char* argv[])
{
    constexpr auto expectedArgumentCount = 2;
    constexpr auto usageExitCode = 2;
    if (argc != expectedArgumentCount)
    {
        std::fprintf(stderr, "usage: LogBench <data directory>\n");
        return usageExitCode;
    }
    log_bench::runBenchmarkTable(std::filesystem::path {argv[1]});
    return 0;
}
