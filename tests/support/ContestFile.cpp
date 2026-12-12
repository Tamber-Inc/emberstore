#include "ContestFile.h"

#include <emberstore/LogFileIO.h>
#include <emberstore/TransactionalDatabase.h>

#include <eacp/Core/Threads/EventLoop.h>
#include <eacp/Core/Utils/Containers.h>
#include <eacp/Network/IPC/Lock.h>

#include <chrono>
#include <cstdio>
#include <cstdlib>
#include <filesystem>
#include <fstream>
#include <optional>
#include <string_view>
#include <system_error>
#include <thread>

namespace emberstore::testing
{
namespace
{
std::string selfExecutable;

constexpr auto exitCodeOk = 0;
constexpr auto exitCodeLockBusy = 2;
constexpr auto exitCodeOperationFailed = 3;
constexpr auto exitCodeTimedOut = 4;
constexpr auto exitCodeCannotOpenLog = 5;
constexpr auto exitCodeUnknownMode = 64;

constexpr auto defaultLockHoldDurationMs = 1000;
constexpr auto announcementWaitTimeout = std::chrono::seconds {5};
constexpr auto announcementPollInterval = std::chrono::milliseconds {5};

// Generous: four writers append a few hundred lines in well under a second.
constexpr auto logReaderDeadline = eacp::Time::MS {60000};

// Pauses spread writes over many compactions by the other process.
constexpr auto pauseBetweenCompactions = std::chrono::milliseconds {40};
constexpr auto pauseBetweenIndexedCompactions = std::chrono::milliseconds {15};
constexpr auto pauseBetweenPacedWrites = std::chrono::milliseconds {20};

// On Windows, Defender scans each freshly compacted file when a process first
// opens it, which can hold the lock past another process's wait timeout.
constexpr auto attemptsPerContendedOperation = 20;

struct ContestInvocation
{
    std::string path;
    std::string mode;
    std::string arg;
};

struct AnnouncementText
{
    const char* line = nullptr;
};

struct AnnouncementWait
{
    std::unique_ptr<eacp::Processes::Process> child;
    std::string_view expectedText;
};

struct SharedLogSpec
{
    std::string root;
    Durability durability = Durability::Atomic;
};

struct LogWriterPlan
{
    Durability durability = Durability::Atomic;
    std::chrono::milliseconds pauseBetweenWrites {0};
    int setCount = logWriterSetCount;
    int attemptsPerWrite = 1;
};

constexpr auto pacedWriterPlan = LogWriterPlan {Durability::Atomic,
                                                pauseBetweenPacedWrites,
                                                pacedLogWriterSetCount,
                                                attemptsPerContendedOperation};
constexpr auto pacedPeriodicSyncWriterPlan =
    LogWriterPlan {Durability::DurableWithinInterval,
                   pauseBetweenPacedWrites,
                   pacedLogWriterSetCount,
                   attemptsPerContendedOperation};

eacp::Vector<std::string> buildContestArguments(const ContestInvocation& invocation)
{
    auto arguments = eacp::Vector<std::string> {};
    arguments.add("--contest-file");
    arguments.add(invocation.path);
    arguments.add(invocation.mode);
    if (!invocation.arg.empty())
        arguments.add(invocation.arg);
    return arguments;
}

std::unique_ptr<eacp::Processes::Process>
    launchInvocation(const ContestInvocation& invocation)
{
    return std::make_unique<eacp::Processes::Process>(
        selfExecutable, buildContestArguments(invocation));
}

void announceLine(const AnnouncementText& announcement)
{
    std::puts(announcement.line);
    std::fflush(stdout);
}

Collection<int> openSharedLog(const SharedLogSpec& spec)
{
    return Database {spec.root, spec.durability, Storage::AppendOnlyLog}
        .collection<int>(sharedLogCollectionName);
}

Collection<IndexedContestItem>
    openIndexedContestCollection(const ContestInvocation& invocation)
{
    return Database {invocation.path, Durability::Atomic, Storage::AppendOnlyLog}
        .collection<IndexedContestItem>(indexedContestCollectionName,
                                        makeIndexedContestFields());
}

long long computeValueSum(Collection<int>& shared)
{
    auto valueSum = 0LL;
    for (const auto value: shared.values())
        valueSum += value;
    return valueSum;
}

int commitCountThroughTransactionalDatabase(const ContestInvocation& invocation)
{
    auto database = TransactionalDatabase {invocation.path};
    database.collection<int>("counts").set(invocation.arg, 1);
    if (!database.commit())
        return exitCodeOperationFailed;
    std::puts("committed");
    return exitCodeOk;
}

int setLogDocumentsAsWriter(const ContestInvocation& invocation,
                            const LogWriterPlan& plan)
{
    auto shared = openSharedLog({invocation.path, plan.durability});
    for (auto index = 0; index < plan.setCount; ++index)
    {
        const auto id = invocation.arg + "-" + std::to_string(index);
        auto isSet = false;
        for (auto attempt = 0; attempt < plan.attemptsPerWrite && !isSet; ++attempt)
            isSet = shared.set(id, index);
        if (!isSet)
            return exitCodeOperationFailed;
        std::this_thread::sleep_for(plan.pauseBetweenWrites);
    }
    std::puts("written");
    return exitCodeOk;
}

int readLogUntilItHolds(const ContestInvocation& invocation)
{
    const auto documentCount = std::stoul(invocation.arg);
    auto shared = openSharedLog({invocation.path});
    auto externalChangeCount = 0;
    shared.watchForExternalChanges([&] { ++externalChangeCount; });
    announceLine({"ready"});

    const auto isComplete = eacp::Threads::runEventLoopUntil(
        [&] { return shared.size() >= documentCount; }, logReaderDeadline);

    const auto valueSum = computeValueSum(shared);
    const auto activity = *shared.logActivity();
    std::printf("documents=%zu valueSum=%lld fullReads=%llu appliedLines=%llu "
                "corrupt=%d externalChanges=%d\n",
                shared.size(),
                valueSum,
                static_cast<unsigned long long>(activity.fullReadCount),
                static_cast<unsigned long long>(activity.appliedLineCount),
                activity.hasCorruptLine ? 1 : 0,
                externalChangeCount);
    return isComplete ? exitCodeOk : exitCodeTimedOut;
}

int compactLogRepeatedly(const ContestInvocation& invocation)
{
    const auto compactionCount = std::stoi(invocation.arg);
    auto shared = openSharedLog({invocation.path});
    for (auto index = 0; index < compactionCount; ++index)
    {
        if (!shared.compact())
        {
            std::printf("compaction %d failed\n", index + 1);
            return exitCodeOperationFailed;
        }
    }
    announceLine({"compacted"});
    return exitCodeOk;
}

bool compactWithRetries(Collection<int>& shared)
{
    for (auto attempt = 0; attempt < attemptsPerContendedOperation; ++attempt)
    {
        if (shared.compact())
            return true;
    }
    return false;
}

bool compactIndexedWithRetries(Collection<IndexedContestItem>& collection)
{
    for (auto attempt = 0; attempt < attemptsPerContendedOperation; ++attempt)
    {
        if (collection.compact())
            return true;
    }
    return false;
}

int compactLogUntilItHolds(const ContestInvocation& invocation)
{
    const auto documentCount = std::stoul(invocation.arg);
    auto shared = openSharedLog({invocation.path});
    const auto deadline = std::chrono::steady_clock::now()
                          + std::chrono::milliseconds {logReaderDeadline.count};
    auto compactionCount = 0;
    do
    {
        if (!compactWithRetries(shared))
        {
            std::printf("compaction %d failed\n", compactionCount + 1);
            return exitCodeOperationFailed;
        }
        ++compactionCount;
        if (compactionCount == 1)
            announceLine({"ready"});
        std::this_thread::sleep_for(pauseBetweenCompactions);
    } while (shared.size() < documentCount
             && std::chrono::steady_clock::now() < deadline);

    std::printf("compactions=%d documents=%zu\n", compactionCount, shared.size());
    return shared.size() >= documentCount ? exitCodeOk : exitCodeTimedOut;
}

int compactIndexedLogUntilItHolds(const ContestInvocation& invocation)
{
    const auto documentCount = std::stoul(invocation.arg);
    auto collection = openIndexedContestCollection(invocation);
    const auto deadline = std::chrono::steady_clock::now()
                          + std::chrono::milliseconds {logReaderDeadline.count};
    auto compactionCount = 0;
    do
    {
        if (!compactIndexedWithRetries(collection))
        {
            std::printf("indexed compaction %d failed\n", compactionCount + 1);
            return exitCodeOperationFailed;
        }
        ++compactionCount;
        if (compactionCount == 1)
            announceLine({"ready"});
        std::this_thread::sleep_for(pauseBetweenIndexedCompactions);
    } while (collection.size() < documentCount
             && std::chrono::steady_clock::now() < deadline);

    const auto activity = *collection.logActivity();
    std::printf("compactions=%d documents=%zu corrupt=%d\n",
                compactionCount,
                collection.size(),
                activity.hasCorruptLine ? 1 : 0);
    if (collection.size() < documentCount || activity.hasCorruptLine)
        return exitCodeTimedOut;
    return exitCodeOk;
}

int readLogWhileHoldingItOpen(const ContestInvocation& invocation)
{
    const auto finalGeneration = std::stoll(invocation.arg);
    auto shared = openSharedLog({invocation.path});
    const auto heldOpen = detail::LogFileReader {shared.filePath()};
    if (!heldOpen.isOpen())
        return exitCodeCannotOpenLog;
    announceLine({"ready"});

    const auto hasReachedFinalGeneration = [&]
    {
        shared.size();
        return shared.logActivity()->generation >= finalGeneration;
    };
    const auto isComplete = eacp::Threads::runEventLoopUntil(
        hasReachedFinalGeneration, logReaderDeadline);

    const auto valueSum = computeValueSum(shared);
    const auto activity = *shared.logActivity();
    std::printf("documents=%zu valueSum=%lld generation=%lld corrupt=%d\n",
                shared.size(),
                valueSum,
                static_cast<long long>(activity.generation),
                activity.hasCorruptLine ? 1 : 0);
    return isComplete ? exitCodeOk : exitCodeTimedOut;
}

std::optional<int> runLogWriterContender(const ContestInvocation& invocation)
{
    if (invocation.mode == "log-write")
        return setLogDocumentsAsWriter(invocation, LogWriterPlan {});
    if (invocation.mode == "log-write-paced")
        return setLogDocumentsAsWriter(invocation, pacedWriterPlan);
    if (invocation.mode == "log-write-paced-periodic-sync")
        return setLogDocumentsAsWriter(invocation, pacedPeriodicSyncWriterPlan);
    if (invocation.mode == "log-compact")
        return compactLogRepeatedly(invocation);
    if (invocation.mode == "log-compact-until")
        return compactLogUntilItHolds(invocation);
    if (invocation.mode == "indexed-log-compact-until")
        return compactIndexedLogUntilItHolds(invocation);
    return std::nullopt;
}

std::optional<int> runDatabaseContender(const ContestInvocation& invocation)
{
    if (invocation.mode == "commit")
        return commitCountThroughTransactionalDatabase(invocation);
    if (invocation.mode == "log-hold-read")
        return readLogWhileHoldingItOpen(invocation);
    if (invocation.mode == "log-read")
        return readLogUntilItHolds(invocation);
    return runLogWriterContender(invocation);
}

int writeFileIgnoringLock(const ContestInvocation& invocation)
{
    auto out = std::ofstream {invocation.path, std::ios::binary | std::ios::trunc};
    out << invocation.arg;
    out.flush();
    std::puts("wrote");
    return exitCodeOk;
}

int runLockModeWhileHolding(const ContestInvocation& invocation)
{
    if (invocation.mode == "try")
        return exitCodeOk;
    if (invocation.mode == "crash")
        std::abort();
    if (invocation.mode == "hold")
    {
        const auto holdForMs = invocation.arg.empty() ? defaultLockHoldDurationMs
                                                      : std::stoi(invocation.arg);
        std::this_thread::sleep_for(std::chrono::milliseconds {holdForMs});
        return exitCodeOk;
    }
    return exitCodeUnknownMode;
}

int runLockContender(const ContestInvocation& invocation)
{
    auto lock = eacp::IPC::Lock {invocation.path};
    auto guard = eacp::IPC::ScopedLock {lock};
    if (!guard.isLocked())
    {
        announceLine({"busy"});
        return exitCodeLockBusy;
    }

    announceLine({"locked"});
    return runLockModeWhileHolding(invocation);
}

int dispatchContestInvocation(const ContestInvocation& invocation)
{
    if (invocation.mode == "write")
        return writeFileIgnoringLock(invocation);
    if (const auto exitCode = runDatabaseContender(invocation))
        return *exitCode;
    return runLockContender(invocation);
}

std::unique_ptr<eacp::Processes::Process> waitForAnnouncement(AnnouncementWait& wait)
{
    if (!wait.child->launched())
        return nullptr;

    const auto deadline = std::chrono::steady_clock::now() + announcementWaitTimeout;
    while (std::chrono::steady_clock::now() < deadline)
    {
        if (wait.child->output().find(wait.expectedText) != std::string::npos)
            return std::move(wait.child);
        if (!wait.child->isRunning())
            return nullptr;
        std::this_thread::sleep_for(announcementPollInterval);
    }
    return nullptr;
}
} // namespace

std::vector<IndexedField<IndexedContestItem>> makeIndexedContestFields()
{
    return {
        indexedField("filePath", &IndexedContestItem::filePath),
        indexedField("encoderHash", &IndexedContestItem::encoderHash),
    };
}

void rememberSelfExecutable(const char* argv0)
{
    auto error = std::error_code {};
    const auto absolute = std::filesystem::absolute(argv0, error);
    selfExecutable = error ? std::string {argv0} : absolute.string();
}

int runIfContestInvocation(int argc, char** argv)
{
    constexpr auto minimumContestArgumentCount = 4;
    if (argc < minimumContestArgumentCount
        || std::string_view {argv[1]} != "--contest-file")
    {
        return -1;
    }

    auto invocation = ContestInvocation {argv[2], argv[3], {}};
    if (argc > minimumContestArgumentCount)
        invocation.arg = argv[4];
    return dispatchContestInvocation(invocation);
}

std::string runContender(const std::string& mode,
                         const std::string& path,
                         const std::string& arg)
{
    const auto invocation = ContestInvocation {path, mode, arg};
    const auto result =
        eacp::Processes::run(selfExecutable, buildContestArguments(invocation));
    return result.output;
}

std::unique_ptr<eacp::Processes::Process> startLockHolder(const std::string& path,
                                                          int holdForMs)
{
    auto wait = AnnouncementWait {
        launchInvocation({path, "hold", std::to_string(holdForMs)}), "locked"};
    return waitForAnnouncement(wait);
}

std::unique_ptr<eacp::Processes::Process> launchContender(const std::string& mode,
                                                          const std::string& path,
                                                          const std::string& arg)
{
    return launchInvocation({path, mode, arg});
}

std::unique_ptr<eacp::Processes::Process> startLogReader(const std::string& root,
                                                         std::size_t documentCount)
{
    auto wait = AnnouncementWait {
        launchInvocation({root, "log-read", std::to_string(documentCount)}),
        "ready"};
    return waitForAnnouncement(wait);
}

std::unique_ptr<eacp::Processes::Process>
    startLogReaderHoldingItOpen(const std::string& root,
                                std::int64_t finalGeneration)
{
    auto wait = AnnouncementWait {
        launchInvocation({root, "log-hold-read", std::to_string(finalGeneration)}),
        "ready"};
    return waitForAnnouncement(wait);
}

std::unique_ptr<eacp::Processes::Process>
    startLogCompactor(const std::string& root, std::size_t documentCount)
{
    auto wait = AnnouncementWait {
        launchInvocation({root, "log-compact-until", std::to_string(documentCount)}),
        "ready"};
    return waitForAnnouncement(wait);
}

std::unique_ptr<eacp::Processes::Process>
    startIndexedLogCompactor(const IndexedCompactorTarget& target)
{
    auto wait =
        AnnouncementWait {launchInvocation({target.root,
                                            "indexed-log-compact-until",
                                            std::to_string(target.documentCount)}),
                          "ready"};
    return waitForAnnouncement(wait);
}
} // namespace emberstore::testing
