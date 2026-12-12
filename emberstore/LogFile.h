#pragma once

#include "AtomicFile.h"
#include "LogFileIO.h"

#include <Miro/Json.h>
#include <eacp/Core/Utils/FilePath.h>
#include <eacp/Core/Utils/Time.h>
#include <eacp/Network/IPC/Lock.h>

#include <atomic>
#include <cstdint>
#include <memory>
#include <optional>
#include <string>
#include <string_view>
#include <utility>

namespace emberstore
{
// The longest a DurableWithinInterval write waits before a background thread
// syncs it to disk.
inline constexpr auto periodicSyncInterval = eacp::Time::MS {1000};

// What one open append-only log collection has done since it was opened.
struct LogActivity
{
    // Reads of the whole log from its first line: the first read, and one more
    // after each compaction or repaired corruption this instance notices.
    std::uint64_t fullReadCount = 0;

    // Committed lines applied to the documents in memory, this instance's own
    // appends included.
    std::uint64_t appliedLineCount = 0;

    // Completed syncs to disk: after writes, from flush(), and in compactions.
    std::uint64_t syncCount = 0;

    // Starts at 1 when the log is created and goes up by one per compaction.
    std::int64_t generation = 0;

    // True while a line that is not the last one fails to parse. Writes are
    // refused until someone repairs the file.
    bool hasCorruptLine = false;
};

namespace detail
{
// Bytes of the log this instance has not applied yet: complete lines, then
// possibly the torn start of a line still being written or never finished.
struct UnappliedLines
{
    // The log was read from its first line, so the documents in memory must be
    // cleared before these lines are applied.
    bool isFullRead = false;
    std::string bytes;
};

// The type-independent half of an append-only log collection: where this
// instance is in the file, the inter-process lock, appends, compaction and
// syncing. CollectionLog<T> adds the documents and their JSON.
//
// The file is JSON lines. The first is a header with the format name, its
// version and the generation; every later line is one committed batch.
class LogFile
{
public:
    explicit LogFile(eacp::FilePath pathToUse);
    ~LogFile();

    LogFile(const LogFile&) = delete;
    LogFile& operator=(const LogFile&) = delete;

    const eacp::FilePath& filePath() const { return path; }

    // nullopt when the file has not changed since the last read, checked with
    // one stat of its size and modification time.
    std::optional<UnappliedLines> readUnappliedLines();
    void markLineApplied(std::uint64_t byteCountWithNewline);
    void reportCorruptLine(std::string_view reason);
    bool hasCorruptLine() const { return isCorrupt; }

    // Runs action while holding the inter-process lock. Returns false without
    // running it when another process keeps the lock past the timeout.
    template <typename Action>
    bool whileHoldingLock(Action&& action)
    {
        if (!createLockIfNeeded())
            return false;
        const auto held = eacp::IPC::ScopedLock {*lock, lockTimeout};
        if (!held)
            return false;
        return std::forward<Action>(action)();
    }

    // Under the lock: refuses a corrupt log, and cuts off a torn last line.
    bool prepareForAppend();

    // Under the lock: appends one line (ending in a newline) with a single
    // write, starting the file with a header when it has none yet.
    bool appendLine(std::string_view line);

    // Under the lock: replaces the log with a header of the next generation
    // followed by documentsLine (empty, or one line ending in a newline). The
    // new file is synced before it is renamed over the log, whatever the
    // durability.
    bool replaceWithCompactedFile(std::string_view documentsLine);

    std::uint64_t getAppliedByteCount() const { return appliedByteCount; }

    // After the lock is released: syncs now, later or never, as asked.
    void syncAfterWrite(Durability durability);
    bool flush();

    LogActivity getActivity() const;

private:
    class PeriodicSync;

    bool createLockIfNeeded();
    bool mustReadFromStart(bool isFirstRead,
                           std::int64_t generationInFile,
                           std::uint64_t fileSize) const;
    void startFullRead(std::int64_t generationInFile, std::uint64_t headerByteCount);
    std::optional<UnappliedLines> forgetEverythingRead(bool isFirstRead);
    void reportCorruptLineNumber(std::uint64_t lineNumber, std::string_view reason);
    bool syncNow();

    // How long a write waits for another process before giving up, the same
    // bound a whole-file Document uses.
    static constexpr auto lockTimeout = eacp::Time::MS {250};

    eacp::FilePath path;
    LogFileAppender appender;
    std::unique_ptr<eacp::IPC::Lock> lock;

    FileStamp stampAtLastRead;
    bool hasReadOnce = false;
    std::uint64_t appliedByteCount = 0;
    std::uint64_t appliedLineNumber = 0;
    std::int64_t generation = 0;
    std::int64_t highestGenerationSeen = 0;
    bool isCorrupt = false;

    std::uint64_t fullReadCount = 0;
    std::uint64_t appliedLineCount = 0;
    std::atomic<std::uint64_t> syncCount {0};

    std::unique_ptr<PeriodicSync> periodicSync;
};

// The JSON of one batch line, or nullopt when it does not parse or is not an
// array of set and remove operations.
std::optional<Miro::JSON> parseBatchLine(std::string_view line);
} // namespace detail
} // namespace emberstore
