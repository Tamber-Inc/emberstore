#pragma once

#include <Miro/Reflect.h>

#include <array>
#include <chrono>
#include <filesystem>
#include <functional>
#include <map>
#include <string>

namespace log_bench
{
using Clock = std::chrono::steady_clock;

struct Row
{
    std::string name;
    int score = 0;
    std::string tag;

    MIRO_REFLECT(name, score, tag)
};

using Rows = std::map<std::string, Row>;

inline constexpr auto collectionSizes =
    std::array<int, 4> {100, 1'000, 10'000, 100'000};
inline constexpr auto collectionName = "rows";

inline constexpr auto appendRepeatCount = 200;
inline constexpr auto syncedRepeatCount = 20;
inline constexpr auto batchRepeatCount = 20;
inline constexpr auto coldOpenRepeatCount = 5;
inline constexpr auto catchUpRepeatCount = 5;
inline constexpr auto catchUpLineCount = 1'000;
inline constexpr auto batchOperationCount = 50;

// A fresh, empty directory per measurement, removed when it goes.
struct ScratchDirectory
{
    explicit ScratchDirectory(std::filesystem::path pathToUse)
        : path(std::move(pathToUse))
    {
        std::filesystem::remove_all(path);
        std::filesystem::create_directories(path);
    }

    ~ScratchDirectory() { std::filesystem::remove_all(path); }

    ScratchDirectory(const ScratchDirectory&) = delete;
    ScratchDirectory& operator=(const ScratchDirectory&) = delete;

    std::string str() const { return path.string(); }

    std::filesystem::path path;
};

struct RowIndex
{
    int value = 0;
};

struct RepeatIndex
{
    int value = 0;
};

struct ExistingRowLookup
{
    int repeat = 0;
    int collectionSize = 1;
};

struct TimingLoopSpec
{
    int repeatCount = 0;
    std::function<void(const RepeatIndex&)> run;
};

struct BenchmarkDataset
{
    std::filesystem::path root;
    const Rows* rows = nullptr;
};

double getMicrosecondsSince(Clock::time_point start);
double getMedianMicroseconds(const TimingLoopSpec& spec);
std::string makeRowId(const RowIndex& index);
Row makeUpdatedRow(const RepeatIndex& repeat);
RowIndex pickExistingRowIndex(const ExistingRowLookup& lookup);
} // namespace log_bench
