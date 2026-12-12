#include "CatalogueBenchReport.h"
#include "CatalogueBenchRunner.h"

#include <eacp/Core/Process/Process.h>

#include <array>
#include <charconv>
#include <cmath>
#include <cstdio>
#include <filesystem>
#include <optional>
#include <string>
#include <string_view>
#include <system_error>
#include <vector>

namespace emberstore::catalogue_bench::detail
{
inline constexpr auto measureSeededFlag = std::string_view {"--measure-seeded"};
inline constexpr auto measureSeededArgumentCount = 5;
inline constexpr auto minimumParentArgumentCount = 2;
inline constexpr auto jsonSampleRecordCount = std::size_t {1'000};
inline constexpr auto nanosecondsPerMillisecond = 1'000'000.0;
inline constexpr auto defaultBenchmarkSizes =
    std::array<std::size_t, 3> {100'000, 1'000'000, 5'000'000};
inline constexpr auto usageExitCode = 2;
inline constexpr auto failureExitCode = 1;

struct CommandLineArgs
{
    int count = 0;
    char** values = nullptr;
};

struct TextToken
{
    std::string_view text;
};

struct ParsedParentPlan
{
    std::filesystem::path dataRoot;
    std::vector<std::size_t> sizes;
};

struct ChildMeasureInvocation
{
    std::string selfExecutable;
    std::filesystem::path databaseDirectory;
    std::size_t recordCount = 0;
    double emptyBatchCommitMs = 0.0;
};

std::optional<std::size_t> parseUnsignedSize(const TextToken& token)
{
    if (token.text.empty())
        return std::nullopt;
    auto parsed = std::size_t {0};
    const auto* const begin = token.text.data();
    const auto* const end = begin + token.text.size();
    const auto result = std::from_chars(begin, end, parsed);
    if (result.ec != std::errc {} || result.ptr != end)
        return std::nullopt;
    return parsed;
}

std::string resolveSelfExecutablePath(const TextToken& argv0)
{
    auto error = std::error_code {};
    const auto absolute = std::filesystem::absolute(argv0.text, error);
    if (error)
        return std::string {argv0.text};
    return absolute.string();
}

bool didChildProcessSucceed(const eacp::Processes::ProcessResult& result)
{
    if (!result.launched)
        return false;
    if (!result.exited)
        return false;
    return result.exitCode == 0;
}

std::optional<SeededMeasurementRequest>
    parseChildMeasurementRequest(const CommandLineArgs& args)
{
    if (args.count != measureSeededArgumentCount)
        return std::nullopt;

    const auto recordCount = parseUnsignedSize({args.values[3]});
    const auto emptyBatchNs = parseUnsignedSize({args.values[4]});
    if (!recordCount || !emptyBatchNs)
        return std::nullopt;
    if (*recordCount < minimumBenchmarkRecordCount)
        return std::nullopt;

    const auto emptyBatchMs =
        static_cast<double>(*emptyBatchNs) / nanosecondsPerMillisecond;
    return SeededMeasurementRequest {
        std::filesystem::path {args.values[2]}, *recordCount, emptyBatchMs};
}

int runChildMeasurementProcess(const CommandLineArgs& args)
{
    const auto request = parseChildMeasurementRequest(args);
    if (!request)
    {
        std::fprintf(stderr,
                     "usage: CatalogueBench --measure-seeded <dir> <count> "
                     "<empty-batch-ns>\n");
        return usageExitCode;
    }

    const auto metrics = runSeededMeasurementSuite(*request);
    if (!metrics)
        return failureExitCode;

    const auto encoded = encodeMetricsForChildOutput(*metrics);
    std::fwrite(encoded.data(), 1, encoded.size(), stdout);
    std::fflush(stdout);
    return 0;
}

std::optional<std::vector<std::size_t>>
    parseBenchmarkSizes(const CommandLineArgs& args)
{
    if (args.count == minimumParentArgumentCount)
    {
        return std::vector<std::size_t> {defaultBenchmarkSizes.begin(),
                                         defaultBenchmarkSizes.end()};
    }

    auto sizes = std::vector<std::size_t> {};
    for (auto argIndex = minimumParentArgumentCount; argIndex < args.count;
         ++argIndex)
    {
        const auto parsed = parseUnsignedSize({args.values[argIndex]});
        if (!parsed || *parsed < minimumBenchmarkRecordCount)
        {
            std::fprintf(stderr,
                         "CatalogueBench: size '%s' must be an integer >= %zu\n",
                         args.values[argIndex],
                         minimumBenchmarkRecordCount);
            return std::nullopt;
        }
        sizes.push_back(*parsed);
    }
    return sizes;
}

std::optional<ParsedParentPlan> parseParentPlan(const CommandLineArgs& args)
{
    if (args.count < minimumParentArgumentCount)
    {
        std::fprintf(stderr, "usage: CatalogueBench <data-directory> [sizes...]\n");
        return std::nullopt;
    }

    const auto sizes = parseBenchmarkSizes(args);
    if (!sizes)
        return std::nullopt;
    return ParsedParentPlan {std::filesystem::path {args.values[1]}, *sizes};
}

eacp::Vector<std::string>
    buildChildArguments(const ChildMeasureInvocation& invocation)
{
    const auto emptyBatchNs = static_cast<std::size_t>(
        std::llround(invocation.emptyBatchCommitMs * nanosecondsPerMillisecond));
    auto childArgs = eacp::Vector<std::string> {};
    childArgs.add(std::string {measureSeededFlag});
    childArgs.add(invocation.databaseDirectory.string());
    childArgs.add(std::to_string(invocation.recordCount));
    childArgs.add(std::to_string(emptyBatchNs));
    return childArgs;
}

std::optional<SizeBenchmarkMetrics>
    runChildMeasurementForSize(const ChildMeasureInvocation& invocation)
{
    const auto result = eacp::Processes::run(invocation.selfExecutable,
                                             buildChildArguments(invocation));
    if (!didChildProcessSucceed(result))
    {
        std::fprintf(stderr,
                     "CatalogueBench: child measurement failed (launched=%d "
                     "exitCode=%d)\n%s\n",
                     result.launched ? 1 : 0,
                     result.exitCode,
                     result.errorOutput.c_str());
        return std::nullopt;
    }

    const auto decoded = decodeMetricsFromChildOutput({result.output});
    if (!decoded)
    {
        std::fprintf(stderr,
                     "CatalogueBench: could not parse child measurement JSON\n%s\n",
                     result.output.c_str());
        return std::nullopt;
    }
    return decoded;
}

std::optional<SizeBenchmarkMetrics>
    runSingleSizeBenchmark(const ChildMeasureInvocation& invocation)
{
    const auto sizeDir = ScratchDirectory {{invocation.databaseDirectory}};
    const auto seedSummary =
        seedCatalogueCollection({sizeDir.path(), invocation.recordCount});
    if (!seedSummary)
        return std::nullopt;
    printSeedProgress({invocation.recordCount, *seedSummary});

    const auto measured = runChildMeasurementForSize(invocation);
    if (!measured)
        return std::nullopt;
    printSizeDetailedReport(*measured);
    return measured;
}

int runParentBenchmarkSuite(const CommandLineArgs& args)
{
    const auto plan = parseParentPlan(args);
    if (!plan)
        return usageExitCode;

    const auto selfExecutable = resolveSelfExecutablePath({args.values[0]});
    const auto jsonSizes =
        measureAverageSerializedJsonBytes({jsonSampleRecordCount});
    const auto emptyRoot =
        ScratchDirectory {{plan->dataRoot / "empty-batch-baseline"}};
    const auto emptyBatchMs =
        measureEmptyCollectionBatchCommitMs({emptyRoot.path()});
    if (!emptyBatchMs)
        return failureExitCode;

    const auto header =
        BenchmarkReportHeader {jsonSizes, emptyBatchTrialCount, *emptyBatchMs};
    printBenchmarkHeader(header);

    auto allMetrics = std::vector<SizeBenchmarkMetrics> {};
    allMetrics.reserve(plan->sizes.size());

    for (const auto recordCount: plan->sizes)
    {
        const auto sizePath =
            plan->dataRoot / ("size-" + std::to_string(recordCount));
        const auto measured = runSingleSizeBenchmark(
            {selfExecutable, sizePath, recordCount, *emptyBatchMs});
        if (!measured)
            return failureExitCode;
        allMetrics.push_back(*measured);
    }

    printSummaryTable(allMetrics, header);
    return 0;
}

bool isChildMeasurementInvocation(const CommandLineArgs& args)
{
    return args.count >= minimumParentArgumentCount
           && std::string_view {args.values[1]} == measureSeededFlag;
}
} // namespace emberstore::catalogue_bench::detail

int main(int argc, char* argv[])
{
    using namespace emberstore::catalogue_bench::detail;
    const auto args = CommandLineArgs {argc, argv};
    if (isChildMeasurementInvocation(args))
        return runChildMeasurementProcess(args);
    return runParentBenchmarkSuite(args);
}
