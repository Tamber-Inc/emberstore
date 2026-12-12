#include "SqliteBench.h"

#include <sqlite3.h>

#include <memory>

namespace log_bench
{
namespace
{
namespace fs = std::filesystem;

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

struct SqlCommandText
{
    const char* sql = nullptr;
};

struct SqliteRowWrite
{
    std::string id;
    Row row;
};

class SqliteStore
{
public:
    SqliteStore(const fs::path& file, SqliteSync sync)
    {
        auto* opened = static_cast<sqlite3*>(nullptr);
        sqlite3_open(file.string().c_str(), &opened);
        database.reset(opened);
        execute({"PRAGMA journal_mode=WAL"});
        if (sync == SqliteSync::Full)
            execute({"PRAGMA synchronous=FULL"});
        else
            execute({"PRAGMA synchronous=NORMAL"});
        execute(
            {"CREATE TABLE IF NOT EXISTS rows (id TEXT PRIMARY KEY, json TEXT)"});
        upsert = prepare({"INSERT OR REPLACE INTO rows (id, json) VALUES (?, ?)"});
        selectAll = prepare({"SELECT id, json FROM rows"});
    }

    void execute(const SqlCommandText& command)
    {
        sqlite3_exec(database.get(), command.sql, nullptr, nullptr, nullptr);
    }

    void set(const SqliteRowWrite& entry)
    {
        const auto json = Miro::toJSONString(entry.row);
        sqlite3_bind_text(upsert.get(),
                          idParameter,
                          entry.id.c_str(),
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
        execute({"BEGIN"});
        for (const auto& [id, row]: rows)
            set({id, row});
        execute({"COMMIT"});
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
    SqliteStatement prepare(const SqlCommandText& command)
    {
        auto* prepared = static_cast<sqlite3_stmt*>(nullptr);
        sqlite3_prepare_v2(
            database.get(), command.sql, untilTerminatingNul, &prepared, nullptr);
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
} // namespace

double timeSqliteSingleUpdates(const BenchmarkDataset& dataset,
                               const SqliteUpdateSpec& spec)
{
    const auto directory = ScratchDirectory {dataset.root};
    auto store = SqliteStore {getSqliteFile(directory), spec.sync};
    store.setInOneTransaction(*dataset.rows);

    const auto collectionSize = static_cast<int>(dataset.rows->size());
    return getMedianMicroseconds(
        {spec.repeatCount,
         [&](const RepeatIndex& repeat)
         {
             const auto target =
                 pickExistingRowIndex({repeat.value, collectionSize});
             store.set({makeRowId(target), makeUpdatedRow(repeat)});
         }});
}

double timeSqliteBatches(const BenchmarkDataset& dataset)
{
    const auto directory = ScratchDirectory {dataset.root};
    auto store = SqliteStore {getSqliteFile(directory), SqliteSync::Normal};
    store.setInOneTransaction(*dataset.rows);

    const auto collectionSize = static_cast<int>(dataset.rows->size());
    return getMedianMicroseconds(
        {batchRepeatCount,
         [&](const RepeatIndex& repeat)
         {
             store.execute({"BEGIN"});
             for (auto operation = 0; operation < batchOperationCount; ++operation)
             {
                 const auto step = repeat.value * batchOperationCount + operation;
                 const auto target = pickExistingRowIndex({step, collectionSize});
                 store.set({makeRowId(target), makeUpdatedRow({step})});
             }
             store.execute({"COMMIT"});
         }});
}

double timeSqliteColdOpen(const BenchmarkDataset& dataset)
{
    const auto directory = ScratchDirectory {dataset.root};
    SqliteStore {getSqliteFile(directory), SqliteSync::Normal}.setInOneTransaction(
        *dataset.rows);
    return getMedianMicroseconds(
        {coldOpenRepeatCount,
         [&](const RepeatIndex&)
         {
             auto store = SqliteStore {getSqliteFile(directory), SqliteSync::Normal};
             store.readEveryRow();
         }});
}
} // namespace log_bench
