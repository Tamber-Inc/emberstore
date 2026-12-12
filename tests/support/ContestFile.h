#pragma once

#include <Miro/Reflect.h>
#include <eacp/Core/Process/Process.h>
#include <emberstore/IndexedField.h>

#include <cstddef>
#include <cstdint>
#include <memory>
#include <string>
#include <vector>

namespace emberstore::testing
{
// Real multi-process contention for file-locking tests, without a second
// binary: the test executable re-invokes *itself* as
//
//   <self> --contest-file <path> <mode> [arg]
//
// and that child becomes a genuine OS process fighting over the file. Modes:
//
//   try          take the lock, report "locked" or "busy", exit (releasing it)
//   hold <ms>    take the lock, report "locked", hold it that long, then exit
//   crash        take the lock, report "locked", then die still holding it
//   write <text> overwrite the file ignoring the lock, as an editor would
//   commit <key> open a TransactionalDatabase rooted at <path>, stage <key> = 1
//                in its "counts" collection, commit, report "committed"
//   log-write <name>
//                set logWriterSetCount ids "<name>-<i>" = i, one append each,
//                in the append-only log collection "shared" under <path>
//   log-read <count>
//                open "shared" under <path>, report "ready", catch up until it
//                holds <count> documents, then report what the log did
//   log-write-paced <name>
//                set pacedLogWriterSetCount ids like log-write, pausing after
//                each append so the appends spread over many compactions by
//                another process, and trying again a write whose lock wait
//                timed out
//   log-write-paced-periodic-sync <name>
//                log-write-paced with DurableWithinInterval, so a background
//                thread syncs the log while other processes compact it
//   log-compact <count>
//                compact "shared" under <path> <count> times, report "compacted"
//   log-compact-until <count>
//                compact "shared" once, report "ready", then keep compacting
//                until it holds <count> documents, and report how often;
//                a compaction whose lock wait timed out is tried again
//   indexed-log-compact-until <count>
//                compact the indexed collection "indexed_shared" once, report
//                "ready", then keep compacting until it holds <count> documents
//   log-hold-read <generation>
//                hold a read handle on "shared" for the whole run, report
//                "ready", catch up until its generation reaches <generation>,
//                then report the documents and generation
//
// Needed because a second lock inside one process only proves the lock binds to
// the descriptor. It says nothing about whether the lock actually crosses a
// process boundary, and nothing at all about the OS releasing it when a holder
// dies — which is the property the design leans on.
//
// Wired up by linking TestContest instead of NanoTestMain; see ContestMain.cpp.

inline constexpr auto logWriterSetCount = 200;
inline constexpr auto pacedLogWriterSetCount = 50;
inline constexpr auto sharedLogCollectionName = "shared";
inline constexpr auto indexedContestCollectionName = "indexed_shared";

struct IndexedContestItem
{
    std::string filePath;
    std::string encoderHash;
    int revision = 0;

    bool operator==(const IndexedContestItem&) const = default;

    MIRO_REFLECT(filePath, encoderHash, revision)
};

struct IndexedCompactorTarget
{
    std::string root;
    std::size_t documentCount = 0;
};

std::vector<IndexedField<IndexedContestItem>> makeIndexedContestFields();

void rememberSelfExecutable(const char* argv0);

// Runs the contender and returns its exit code when argv is a --contest-file
// invocation; returns -1 otherwise, meaning "carry on and run the tests".
int runIfContestInvocation(int argc, char** argv);

std::string runContender(const std::string& mode,
                         const std::string& path,
                         const std::string& arg = {});

std::unique_ptr<eacp::Processes::Process> startLockHolder(const std::string& path,
                                                          int holdForMs);

std::unique_ptr<eacp::Processes::Process> launchContender(const std::string& mode,
                                                          const std::string& path,
                                                          const std::string& arg);

std::unique_ptr<eacp::Processes::Process> startLogReader(const std::string& root,
                                                         std::size_t documentCount);

std::unique_ptr<eacp::Processes::Process>
    startLogReaderHoldingItOpen(const std::string& root,
                                std::int64_t finalGeneration);

std::unique_ptr<eacp::Processes::Process>
    startLogCompactor(const std::string& root, std::size_t documentCount);

std::unique_ptr<eacp::Processes::Process>
    startIndexedLogCompactor(const IndexedCompactorTarget& target);
} // namespace emberstore::testing
