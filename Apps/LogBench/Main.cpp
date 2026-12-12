// LogBench times a collection kept as one JSON file against the same collection
// kept as an append-only log, with SQLite in WAL mode beside them, at several
// collection sizes. Every number is the median of repeated runs, in
// microseconds.
//
//   LogBench <data directory>
//
// The data directory decides the medium: a sync on tmpfs costs nothing, so
// point it at a real disk to see what a sync costs.

#include <emberstore/Emberstore.h>

#include <sqlite3.h>

#include <algorithm>
#include <array>
#include <chrono>
#include <cstdio>
#include <filesystem>
#include <functional>
#include <map>
#include <memory>
#include <random>
#include <string>
#include <vector>

namespace
{
using namespace emberstore;
namespace fs = std::filesystem;
using Clock = std::chrono::steady_clock;

struct Row
{
    std::string name;
    int score = 0;
    std::string tag;

    MIRO_REFLECT(name, score, tag)
};

using Rows = std::map<std::string, Row>;

constexpr auto collectionSizes = std::array<int, 4> {100, 1'000, 10'000, 100'000};
constexpr auto collectionName = "rows";

constexpr auto appendRepeatCount = 200;
constexpr auto syncedRepeatCount = 20;
constexpr auto batchRepeatCount = 20;
constexpr auto coldOpenRepeatCount = 5;
constexpr auto catchUpRepeatCount = 5;
constexpr auto catchUpLineCount = 1'000;
constexpr auto batchOperationCount = 50;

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

double getMicrosecondsSince(Clock::time_point start)
{
    const auto elapsed = std::chrono::duration<double> {Clock::now() - start};
    return elapsed.count() * microsecondsPerSecond;
}

double getMedian(std::vector<double> samples)
{
    std::sort(samples.begin(), samples.end());
    return samples[samples.size() / 2];
}

double timeMedianMicroseconds(int repeatCount, const std::function<void(int)>& run)
{
    auto samples = std::vector<double> {};
    for (auto repeat = 0; repeat < repeatCount; ++repeat)
    {
        const auto start = Clock::now();
        run(repeat);
        samples.push_back(getMicrosecondsSince(start));
    }
    return getMedian(std::move(samples));
}

std::string makeId(int index) { return "row-" + std::to_string(index); }

Rows makeRows(int count)
{
    // NOLINTNEXTLINE(cert-msc51-cpp): a fixed seed keeps the rows the same on every run
    auto random = std::mt19937 {rowSeed};
    auto rows = Rows {};
    for (auto index = 0; index < count; ++index)
    {
        rows.emplace(makeId(index),
                     Row {"name-" + std::to_string(random() % nameVariety),
                          static_cast<int>(random() % scoreVariety),
                          "tag-" + std::to_string(random() % tagVariety)});
    }
    return rows;
}

Row makeUpdate(int repeat) { return Row {"updated", repeat, "tag-updated"}; }

// A fresh, empty directory per measurement, removed when it goes.
struct ScratchDirectory
{
    explicit ScratchDirectory(fs::path pathToUse)
        : path(std::move(pathToUse))
    {
        fs::remove_all(path);
        fs::create_directories(path);
    }

    ~ScratchDirectory() { fs::remove_all(path); }

    ScratchDirectory(const ScratchDirectory&) = delete;
    ScratchDirectory& operator=(const ScratchDirectory&) = delete;

    std::string str() const { return path.string(); }

    fs::path path;
};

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

int getWholeFileRepeatCount(int collectionSize)
{
    return std::max(fewestWholeFileRepeats, wholeFileRepeatBudget / collectionSize);
}

int pickExistingIndex(int repeat, int collectionSize)
{
    return repeat % collectionSize;
}

struct SingleUpdateRun
{
    Storage storage = Storage::WholeFile;
    Durability durability = Durability::Atomic;
    int repeatCount = 0;
};

double timeSingleUpdates(const fs::path& root,
                         const Rows& rows,
                         const SingleUpdateRun& run)
{
    const auto directory = ScratchDirectory {root};
    seedCollection(directory, run.storage, rows);
    auto collection = openDatabase(directory, run.storage, run.durability)
                          .collection<Row>(collectionName);
    collection.size();

    const auto collectionSize = static_cast<int>(rows.size());
    return timeMedianMicroseconds(
        run.repeatCount,
        [&](int repeat)
        {
            collection.set(makeId(pickExistingIndex(repeat, collectionSize)),
                           makeUpdate(repeat));
        });
}

double timeBatches(const fs::path& root, Storage storage, const Rows& rows)
{
    const auto directory = ScratchDirectory {root};
    seedCollection(directory, storage, rows);
    auto database =
        TransactionalDatabase {directory.str(), Durability::Atomic, storage};
    auto& collection = database.collection<Row>(collectionName);
    collection.size();

    const auto collectionSize = static_cast<int>(rows.size());
    return timeMedianMicroseconds(
        batchRepeatCount,
        [&](int repeat)
        {
            for (auto operation = 0; operation < batchOperationCount; ++operation)
            {
                const auto index = repeat * batchOperationCount + operation;
                collection.set(makeId(pickExistingIndex(index, collectionSize)),
                               makeUpdate(index));
            }
            database.commit();
        });
}

double timeColdOpen(const fs::path& root, Storage storage, const Rows& rows)
{
    const auto directory = ScratchDirectory {root};
    seedCollection(directory, storage, rows);
    return timeMedianMicroseconds(
        coldOpenRepeatCount,
        [&](int)
        {
            auto collection =
                openDatabase(directory, storage).collection<Row>(collectionName);
            collection.size();
        });
}

// The reader is open and current; another instance then writes
// writeCount single updates, and the reader's next read is timed.
double timeCatchUp(const fs::path& root,
                   Storage storage,
                   const Rows& rows,
                   int writeCount)
{
    const auto directory = ScratchDirectory {root};
    seedCollection(directory, storage, rows);
    auto reader = openDatabase(directory, storage).collection<Row>(collectionName);
    auto writer = openDatabase(directory, storage).collection<Row>(collectionName);
    reader.size();

    const auto collectionSize = static_cast<int>(rows.size());
    auto samples = std::vector<double> {};
    for (auto repeat = 0; repeat < catchUpRepeatCount; ++repeat)
    {
        for (auto line = 0; line < writeCount; ++line)
        {
            const auto index = repeat * writeCount + line;
            writer.set(makeId(pickExistingIndex(index, collectionSize)),
                       makeUpdate(index));
        }
        const auto start = Clock::now();
        reader.size();
        samples.push_back(getMicrosecondsSince(start));
    }
    return getMedian(std::move(samples));
}

// --- SQLite ---------------------------------------------------------------

struct CloseSqliteDatabase
{
    void operator()(sqlite3* database) const { sqlite3_close(database); }
};

struct FinalizeSqliteStatement
{
    void operator()(sqlite3_stmt* statement) const { sqlite3_finalize(statement); }
};

// SQLite numbers statement parameters from 1 and result columns from 0, and
// reads a text length of -1 as "up to the terminating NUL".
constexpr auto idParameter = 1;
constexpr auto jsonParameter = 2;
constexpr auto idColumn = 0;
constexpr auto jsonColumn = 1;
constexpr auto untilTerminatingNul = -1;

using SqliteDatabase = std::unique_ptr<sqlite3, CloseSqliteDatabase>;
using SqliteStatement = std::unique_ptr<sqlite3_stmt, FinalizeSqliteStatement>;

enum class SqliteSync
{
    Normal,
    Full,
};

class SqliteStore
{
public:
    SqliteStore(const fs::path& file, SqliteSync sync)
    {
        auto* opened = static_cast<sqlite3*>(nullptr);
        sqlite3_open(file.string().c_str(), &opened);
        database.reset(opened);
        execute("PRAGMA journal_mode=WAL");
        if (sync == SqliteSync::Full)
            execute("PRAGMA synchronous=FULL");
        else
            execute("PRAGMA synchronous=NORMAL");
        execute("CREATE TABLE IF NOT EXISTS rows (id TEXT PRIMARY KEY, json TEXT)");
        upsert = prepare("INSERT OR REPLACE INTO rows (id, json) VALUES (?, ?)");
        selectAll = prepare("SELECT id, json FROM rows");
    }

    void execute(const char* sql)
    {
        sqlite3_exec(database.get(), sql, nullptr, nullptr, nullptr);
    }

    void set(const std::string& id, const Row& row)
    {
        const auto json = Miro::toJSONString(row);
        sqlite3_bind_text(upsert.get(),
                          idParameter,
                          id.c_str(),
                          untilTerminatingNul,
                          SQLITE_TRANSIENT);
        sqlite3_bind_text(upsert.get(),
                          jsonParameter,
                          json.c_str(),
                          untilTerminatingNul,
                          SQLITE_TRANSIENT);
        sqlite3_step(upsert.get());
        sqlite3_reset(upsert.get());
    }

    void setInOneTransaction(const Rows& rows)
    {
        execute("BEGIN");
        for (const auto& [id, row]: rows)
            set(id, row);
        execute("COMMIT");
    }

    Rows readEveryRow()
    {
        auto rows = Rows {};
        while (sqlite3_step(selectAll.get()) == SQLITE_ROW)
        {
            const auto* const idText =
                sqlite3_column_text(selectAll.get(), idColumn);
            const auto* const jsonText =
                sqlite3_column_text(selectAll.get(), jsonColumn);
            const auto* const id = reinterpret_cast<const char*>(idText);
            const auto* const json = reinterpret_cast<const char*>(jsonText);
            rows.emplace(id, Miro::createFromJSONString<Row>(json));
        }
        sqlite3_reset(selectAll.get());
        return rows;
    }

private:
    SqliteStatement prepare(const char* sql)
    {
        auto* prepared = static_cast<sqlite3_stmt*>(nullptr);
        sqlite3_prepare_v2(
            database.get(), sql, untilTerminatingNul, &prepared, nullptr);
        return SqliteStatement {prepared};
    }

    SqliteDatabase database;
    SqliteStatement upsert;
    SqliteStatement selectAll;
};

fs::path getSqliteFile(const ScratchDirectory& directory)
{
    return directory.path / "rows.sqlite";
}

double timeSqliteSingleUpdates(const fs::path& root,
                               SqliteSync sync,
                               const Rows& rows,
                               int repeatCount)
{
    const auto directory = ScratchDirectory {root};
    auto store = SqliteStore {getSqliteFile(directory), sync};
    store.setInOneTransaction(rows);

    const auto collectionSize = static_cast<int>(rows.size());
    return timeMedianMicroseconds(
        repeatCount,
        [&](int repeat)
        {
            store.set(makeId(pickExistingIndex(repeat, collectionSize)),
                      makeUpdate(repeat));
        });
}

double timeSqliteBatches(const fs::path& root, const Rows& rows)
{
    const auto directory = ScratchDirectory {root};
    auto store = SqliteStore {getSqliteFile(directory), SqliteSync::Normal};
    store.setInOneTransaction(rows);

    const auto collectionSize = static_cast<int>(rows.size());
    return timeMedianMicroseconds(
        batchRepeatCount,
        [&](int repeat)
        {
            store.execute("BEGIN");
            for (auto operation = 0; operation < batchOperationCount; ++operation)
            {
                const auto index = repeat * batchOperationCount + operation;
                store.set(makeId(pickExistingIndex(index, collectionSize)),
                          makeUpdate(index));
            }
            store.execute("COMMIT");
        });
}

double timeSqliteColdOpen(const fs::path& root, const Rows& rows)
{
    const auto directory = ScratchDirectory {root};
    SqliteStore {getSqliteFile(directory), SqliteSync::Normal}.setInOneTransaction(
        rows);
    return timeMedianMicroseconds(
        coldOpenRepeatCount,
        [&](int)
        {
            auto store = SqliteStore {getSqliteFile(directory), SqliteSync::Normal};
            store.readEveryRow();
        });
}

// --- Report ---------------------------------------------------------------

struct Measurement
{
    std::string label;
    std::function<double(const fs::path&, const Rows&)> run;
};

std::vector<Measurement> listUpdateMeasurements()
{
    return {
        {"JSON file: one update",
         [](const fs::path& root, const Rows& rows)
         {
             const auto repeatCount =
                 getWholeFileRepeatCount(static_cast<int>(rows.size()));
             return timeSingleUpdates(
                 root, rows, {Storage::WholeFile, Durability::Atomic, repeatCount});
         }},
        {"log, no sync: one update",
         [](const fs::path& root, const Rows& rows)
         {
             return timeSingleUpdates(
                 root,
                 rows,
                 {Storage::AppendOnlyLog, Durability::Atomic, appendRepeatCount});
         }},
        {"log, sync every write: one update",
         [](const fs::path& root, const Rows& rows)
         {
             return timeSingleUpdates(
                 root,
                 rows,
                 {Storage::AppendOnlyLog, Durability::Durable, syncedRepeatCount});
         }},
        {"SQLite WAL NORMAL: one update",
         [](const fs::path& root, const Rows& rows)
         {
             return timeSqliteSingleUpdates(
                 root, SqliteSync::Normal, rows, appendRepeatCount);
         }},
        {"SQLite WAL FULL: one update",
         [](const fs::path& root, const Rows& rows)
         {
             return timeSqliteSingleUpdates(
                 root, SqliteSync::Full, rows, syncedRepeatCount);
         }},
    };
}

std::vector<Measurement> listBatchMeasurements()
{
    return {
        {"JSON file: 50-update batch",
         [](const fs::path& root, const Rows& rows)
         { return timeBatches(root, Storage::WholeFile, rows); }},
        {"log, no sync: 50-update batch",
         [](const fs::path& root, const Rows& rows)
         { return timeBatches(root, Storage::AppendOnlyLog, rows); }},
        {"SQLite WAL NORMAL: 50-update transaction",
         [](const fs::path& root, const Rows& rows)
         { return timeSqliteBatches(root, rows); }},
    };
}

std::vector<Measurement> listReadMeasurements()
{
    return {
        {"JSON file: cold open",
         [](const fs::path& root, const Rows& rows)
         { return timeColdOpen(root, Storage::WholeFile, rows); }},
        {"log: cold open",
         [](const fs::path& root, const Rows& rows)
         { return timeColdOpen(root, Storage::AppendOnlyLog, rows); }},
        {"SQLite: cold open, read every row",
         [](const fs::path& root, const Rows& rows)
         { return timeSqliteColdOpen(root, rows); }},
        {"JSON file: reader reloads after any write",
         [](const fs::path& root, const Rows& rows)
         {
             return timeCatchUp(
                 root, Storage::WholeFile, rows, writesBeforeWholeFileReload);
         }},
        {"log: reader catches up on 1,000 lines",
         [](const fs::path& root, const Rows& rows)
         {
             return timeCatchUp(
                 root, Storage::AppendOnlyLog, rows, catchUpLineCount);
         }},
    };
}

constexpr auto labelColumnWidth = 45;
constexpr auto numberColumnWidth = 12;
constexpr auto cellPadding = 2;

std::string makeRule(int columnWidth)
{
    return std::string(static_cast<std::size_t>(columnWidth + cellPadding), '-');
}

void printHeaderRow()
{
    std::printf("| %-*s |", labelColumnWidth, "median microseconds");
    for (const auto size: collectionSizes)
        std::printf(" %*d |", numberColumnWidth, size);
    std::printf("\n|%s|", makeRule(labelColumnWidth).c_str());
    for (auto column = std::size_t {0}; column < collectionSizes.size(); ++column)
        std::printf("%s|", makeRule(numberColumnWidth).c_str());
    std::printf("\n");
}
} // namespace

int main(int argc, char* argv[])
{
    constexpr auto expectedArgumentCount = 2;
    if (argc != expectedArgumentCount)
    {
        std::fprintf(stderr, "usage: LogBench <data directory>\n");
        return 2;
    }
    const auto dataRoot = fs::path {argv[1]};

    auto rowsBySize = std::vector<Rows> {};
    for (const auto size: collectionSizes)
        rowsBySize.push_back(makeRows(size));

    auto measurements = listUpdateMeasurements();
    for (auto& measurement: listBatchMeasurements())
        measurements.push_back(std::move(measurement));
    for (auto& measurement: listReadMeasurements())
        measurements.push_back(std::move(measurement));

    printHeaderRow();
    for (const auto& measurement: measurements)
    {
        std::printf("| %-*s |", labelColumnWidth, measurement.label.c_str());
        for (const auto& rows: rowsBySize)
        {
            const auto median = measurement.run(dataRoot / "run", rows);
            std::printf(" %*.1f |", numberColumnWidth, median);
            std::fflush(stdout);
        }
        std::printf("\n");
    }
    return 0;
}
