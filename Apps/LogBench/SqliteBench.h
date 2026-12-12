#pragma once

#include "LogBenchTypes.h"

namespace log_bench
{
enum class SqliteSync
{
    Normal,
    Full,
};

struct SqliteUpdateSpec
{
    SqliteSync sync = SqliteSync::Normal;
    int repeatCount = 0;
};

double timeSqliteSingleUpdates(const BenchmarkDataset& dataset,
                               const SqliteUpdateSpec& spec);
double timeSqliteBatches(const BenchmarkDataset& dataset);
double timeSqliteColdOpen(const BenchmarkDataset& dataset);
} // namespace log_bench
