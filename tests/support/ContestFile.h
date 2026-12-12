#pragma once

#include <eacp/Core/Process/Process.h>

#include <cstddef>
#include <cstdint>
#include <memory>
#include <string>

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

// How many documents each log-write contender sets.
inline constexpr auto logWriterSetCount = 200;

// How many documents each paced log-write contender sets.
inline constexpr auto pacedLogWriterSetCount = 50;

// The append-only log collection the log-write and log-read contenders share.
inline constexpr auto sharedLogCollectionName = "shared";

// Records argv[0] so children can be launched from this same executable.
void rememberSelfExecutable(const char* argv0);

// Runs the contender and returns its exit code when argv is a --contest-file
// invocation; returns -1 otherwise, meaning "carry on and run the tests".
int runIfContestInvocation(int argc, char** argv);

// Launches a contender and blocks until it exits, returning what it printed
// ("locked", "busy", "wrote").
std::string runContender(const std::string& mode,
                         const std::string& path,
                         const std::string& arg = {});

// Launches a contender that takes the lock and holds it, returning once the
// child has *announced* it holds the lock — so a caller tests against a known
// state rather than racing the child's startup. Null if it never got there.
std::unique_ptr<eacp::Processes::Process> startLockHolder(const std::string& path,
                                                          int holdForMs);

// Launches a contender without waiting for it; launched() says whether it started.
std::unique_ptr<eacp::Processes::Process> launchContender(const std::string& mode,
                                                          const std::string& path,
                                                          const std::string& arg);

// Launches a log-read contender and returns once it has read the log and said
// "ready". Null if it never got there.
std::unique_ptr<eacp::Processes::Process> startLogReader(const std::string& root,
                                                         std::size_t documentCount);

// Launches a log-hold-read contender and returns once it holds the log open.
std::unique_ptr<eacp::Processes::Process>
    startLogReaderHoldingItOpen(const std::string& root,
                                std::int64_t finalGeneration);

// Launches a log-compact-until contender and returns once it has compacted the
// log the first time.
std::unique_ptr<eacp::Processes::Process>
    startLogCompactor(const std::string& root, std::size_t documentCount);
} // namespace emberstore::testing
