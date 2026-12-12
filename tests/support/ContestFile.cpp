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

eacp::Vector<std::string> contestArguments(const std::string& path,
                                           const std::string& mode,
                                           const std::string& arg)
{
    auto arguments = eacp::Vector<std::string> {};
    arguments.add("--contest-file");
    arguments.add(path);
    arguments.add(mode);
    if (!arg.empty())
        arguments.add(arg);
    return arguments;
}

int commitCountThroughTransactionalDatabase(const std::string& root,
                                            const std::string& key)
{
    auto database = TransactionalDatabase {root};
    database.collection<int>("counts").set(key, 1);
    if (!database.commit())
        return 3;
    std::puts("committed");
    return 0;
}

// Generous: four writers append a few hundred lines in well under a second.
constexpr auto logReaderDeadline = eacp::Time::MS {60000};

// The pauses spread the paced writers' appends over many compactions.
constexpr auto pauseBetweenCompactions = std::chrono::milliseconds {40};
constexpr auto pauseBetweenPacedWrites = std::chrono::milliseconds {20};

// On Windows, Defender scans each freshly compacted file when a process first
// opens it, which can keep the lock held past another process's 250 ms
// timeout. A write or compaction that times out changed nothing, so the paced
// contenders try it again.
constexpr auto attemptsPerContendedOperation = 20;

// How one log-write contender writes.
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

Collection<int> openSharedLog(const std::string& root,
                              Durability durability = Durability::Atomic)
{
    return Database {root, durability, Storage::AppendOnlyLog}.collection<int>(
        sharedLogCollectionName);
}

void announce(const char* announcement)
{
    std::puts(announcement);
    std::fflush(stdout);
}

int setLogDocumentsAsWriter(const std::string& root,
                            const std::string& name,
                            const LogWriterPlan& plan)
{
    auto shared = openSharedLog(root, plan.durability);
    for (auto index = 0; index < plan.setCount; ++index)
    {
        const auto id = name + "-" + std::to_string(index);
        auto isSet = false;
        for (auto attempt = 0; attempt < plan.attemptsPerWrite && !isSet; ++attempt)
            isSet = shared.set(id, index);
        if (!isSet)
            return 3;
        std::this_thread::sleep_for(plan.pauseBetweenWrites);
    }
    std::puts("written");
    return 0;
}

int readLogUntilItHolds(const std::string& root, std::size_t documentCount)
{
    auto shared = openSharedLog(root);
    auto externalChangeCount = 0;
    shared.watchForExternalChanges([&] { ++externalChangeCount; });
    std::puts("ready");
    std::fflush(stdout);

    const auto isComplete = eacp::Threads::runEventLoopUntil(
        [&] { return shared.size() >= documentCount; }, logReaderDeadline);

    auto valueSum = 0LL;
    for (const auto value: shared.values())
        valueSum += value;
    const auto activity = *shared.logActivity();
    std::printf("documents=%zu valueSum=%lld fullReads=%llu appliedLines=%llu "
                "corrupt=%d externalChanges=%d\n",
                shared.size(),
                valueSum,
                static_cast<unsigned long long>(activity.fullReadCount),
                static_cast<unsigned long long>(activity.appliedLineCount),
                activity.hasCorruptLine ? 1 : 0,
                externalChangeCount);
    return isComplete ? 0 : 4;
}

int compactLogRepeatedly(const std::string& root, int compactionCount)
{
    auto shared = openSharedLog(root);
    for (auto index = 0; index < compactionCount; ++index)
    {
        if (!shared.compact())
        {
            std::printf("compaction %d failed\n", index + 1);
            return 3;
        }
    }
    announce("compacted");
    return 0;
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

// Compacts until the log holds documentCount documents, so the compactions
// overlap whatever the writer processes append meanwhile.
int compactLogUntilItHolds(const std::string& root, std::size_t documentCount)
{
    auto shared = openSharedLog(root);
    const auto deadline = std::chrono::steady_clock::now()
                          + std::chrono::milliseconds {logReaderDeadline.count};
    auto compactionCount = 0;
    do
    {
        if (!compactWithRetries(shared))
        {
            std::printf("compaction %d failed\n", compactionCount + 1);
            return 3;
        }
        ++compactionCount;
        if (compactionCount == 1)
            announce("ready");
        std::this_thread::sleep_for(pauseBetweenCompactions);
    } while (shared.size() < documentCount
             && std::chrono::steady_clock::now() < deadline);

    std::printf("compactions=%d documents=%zu\n", compactionCount, shared.size());
    return shared.size() >= documentCount ? 0 : 4;
}

// Keeps a read handle on the log for the whole run, as a reader caught in the
// middle of a read has, and catches up in a loop until compactions elsewhere
// have raised the generation to finalGeneration.
int readLogWhileHoldingItOpen(const std::string& root, std::int64_t finalGeneration)
{
    auto shared = openSharedLog(root);
    const auto heldOpen = detail::LogFileReader {shared.filePath()};
    if (!heldOpen.isOpen())
        return 5;
    announce("ready");

    const auto hasReachedFinalGeneration = [&]
    {
        // size() catches up with the file before it answers.
        shared.size();
        return shared.logActivity()->generation >= finalGeneration;
    };
    const auto isComplete = eacp::Threads::runEventLoopUntil(
        hasReachedFinalGeneration, logReaderDeadline);

    auto valueSum = 0LL;
    for (const auto value: shared.values())
        valueSum += value;
    const auto activity = *shared.logActivity();
    std::printf("documents=%zu valueSum=%lld generation=%lld corrupt=%d\n",
                shared.size(),
                valueSum,
                static_cast<long long>(activity.generation),
                activity.hasCorruptLine ? 1 : 0);
    return isComplete ? 0 : 4;
}

// The modes that write the append-only log; nullopt for any other mode.
std::optional<int> runLogWriterContender(const std::string& mode,
                                         const std::string& path,
                                         const std::string& arg)
{
    if (mode == "log-write")
        return setLogDocumentsAsWriter(path, arg, LogWriterPlan {});
    if (mode == "log-write-paced")
        return setLogDocumentsAsWriter(path, arg, pacedWriterPlan);
    if (mode == "log-write-paced-periodic-sync")
        return setLogDocumentsAsWriter(path, arg, pacedPeriodicSyncWriterPlan);
    if (mode == "log-compact")
        return compactLogRepeatedly(path, std::stoi(arg));
    if (mode == "log-compact-until")
        return compactLogUntilItHolds(path, std::stoul(arg));
    return std::nullopt;
}

// The modes that go through a database rather than the lock alone; nullopt for
// any other mode.
std::optional<int> runDatabaseContender(const std::string& mode,
                                        const std::string& path,
                                        const std::string& arg)
{
    if (mode == "commit")
        return commitCountThroughTransactionalDatabase(path, arg);
    if (mode == "log-hold-read")
        return readLogWhileHoldingItOpen(path, std::stoll(arg));
    if (mode == "log-read")
        return readLogUntilItHolds(path, std::stoul(arg));
    return runLogWriterContender(mode, path, arg);
}

std::unique_ptr<eacp::Processes::Process>
    waitForAnnouncement(std::unique_ptr<eacp::Processes::Process> child,
                        std::string_view announcement)
{
    if (!child->launched())
        return nullptr;

    const auto deadline =
        std::chrono::steady_clock::now() + std::chrono::seconds {5};
    while (std::chrono::steady_clock::now() < deadline)
    {
        if (child->output().find(announcement) != std::string::npos)
            return child;
        if (!child->isRunning())
            return nullptr; // died before announcing
        std::this_thread::sleep_for(std::chrono::milliseconds {5});
    }
    return nullptr;
}
} // namespace

void rememberSelfExecutable(const char* argv0)
{
    auto error = std::error_code {};
    const auto absolute = std::filesystem::absolute(argv0, error);
    selfExecutable = error ? std::string {argv0} : absolute.string();
}

int runIfContestInvocation(int argc, char** argv)
{
    if (argc < 4 || std::string {argv[1]} != "--contest-file")
        return -1;

    const auto path = std::string {argv[2]};
    const auto mode = std::string {argv[3]};
    const auto arg = argc > 4 ? std::string {argv[4]} : std::string {};

    // Ignores the lock entirely — what a text editor does.
    if (mode == "write")
    {
        auto out = std::ofstream {path, std::ios::binary | std::ios::trunc};
        out << arg;
        out.flush();
        std::puts("wrote");
        return 0;
    }

    if (const auto exitCode = runDatabaseContender(mode, path, arg))
        return *exitCode;

    // path is the lock *name* the Document locks under (its file path); eacp
    // maps it to a lock file of its own, so contending here is real contention.
    auto lock = eacp::IPC::Lock {path};
    auto guard = eacp::IPC::ScopedLock {lock};
    if (!guard.isLocked())
    {
        std::puts("busy");
        std::fflush(stdout);
        return 2;
    }

    // Announced before doing anything else, so the parent can wait for a known
    // state instead of guessing when we got the lock.
    std::puts("locked");
    std::fflush(stdout);

    if (mode == "try")
        return 0; // released on exit

    if (mode == "crash")
        std::abort(); // die holding it; only the OS can clean this up

    if (mode == "hold")
    {
        const auto holdForMs = arg.empty() ? 1000 : std::stoi(arg);
        std::this_thread::sleep_for(std::chrono::milliseconds {holdForMs});
        return 0;
    }

    return 64; // unknown mode
}

std::string runContender(const std::string& mode,
                         const std::string& path,
                         const std::string& arg)
{
    const auto result =
        eacp::Processes::run(selfExecutable, contestArguments(path, mode, arg));
    return result.output;
}

std::unique_ptr<eacp::Processes::Process> startLockHolder(const std::string& path,
                                                          int holdForMs)
{
    // Wait for the child to say it has the lock.
    return waitForAnnouncement(
        launchContender("hold", path, std::to_string(holdForMs)), "locked");
}

std::unique_ptr<eacp::Processes::Process> launchContender(const std::string& mode,
                                                          const std::string& path,
                                                          const std::string& arg)
{
    return std::make_unique<eacp::Processes::Process>(
        selfExecutable, contestArguments(path, mode, arg));
}

std::unique_ptr<eacp::Processes::Process> startLogReader(const std::string& root,
                                                         std::size_t documentCount)
{
    return waitForAnnouncement(
        launchContender("log-read", root, std::to_string(documentCount)), "ready");
}
std::unique_ptr<eacp::Processes::Process>
    startLogReaderHoldingItOpen(const std::string& root,
                                std::int64_t finalGeneration)
{
    return waitForAnnouncement(
        launchContender("log-hold-read", root, std::to_string(finalGeneration)),
        "ready");
}

std::unique_ptr<eacp::Processes::Process>
    startLogCompactor(const std::string& root, std::size_t documentCount)
{
    return waitForAnnouncement(
        launchContender("log-compact-until", root, std::to_string(documentCount)),
        "ready");
}
} // namespace emberstore::testing
