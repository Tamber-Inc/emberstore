#pragma once

#include "AtomicFile.h"
#include "LogFileIO.h"
#include "LogFormat.h"
#include "PeriodicSync.h"

#include <eacp/Core/Utils/FilePath.h>
#include <eacp/Core/Utils/Time.h>
#include <eacp/Network/IPC/Lock.h>

#include <atomic>
#include <cstdint>
#include <memory>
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

    // Committed frames applied to this instance, including its own appends.
    std::uint64_t appliedLineCount = 0;

    // Completed syncs to disk: after writes, from flush(), and in compactions.
    std::uint64_t syncCount = 0;

    // Starts at 1 when the log is created and goes up by one per compaction.
    std::int64_t generation = 0;

    // True while a frame before a torn tail fails verification or parsing.
    // Writes and compactions are refused until the file is repaired.
    bool hasCorruptLine = false;
};

namespace detail
{
enum class CatchUpKind
{
    Unchanged,
    Cleared,
    Incremental,
    FullReload,
    Corrupt,
};

struct CatchUpInspection
{
    CatchUpKind kind = CatchUpKind::Unchanged;
    std::shared_ptr<const LogFileReader> reader;
    FileStamp stamp;
    std::uint64_t fileSize = 0;
    std::uint64_t headerByteCount = 0;
    std::uint64_t resumeOffset = 0;
    std::int64_t generation = 0;
    std::string_view corruptionReason;
};

struct AppliedFrameRecord
{
    std::uint64_t frameOffset = 0;
    std::uint64_t frameByteCount = 0;
    std::uint32_t frameCrc32 = 0;
};

struct RebuiltLogState
{
    std::uint64_t validEndOffset = 0;
    std::uint64_t appliedFrameCount = 0;
    std::uint64_t lastFrameOffset = 0;
    std::uint32_t lastFrameCrc32 = 0;
};

struct AppendFrameResult
{
    bool succeeded = false;
    bool isNewFile = false;
    std::uint64_t frameOffset = 0;
    std::uint64_t payloadOffset = 0;
};

struct CompactedCommitRequest
{
    eacp::FilePath tempLogPath;
    eacp::FilePath tempIndexPath;
    eacp::FilePath finalIndexPath;
    std::int64_t nextGeneration = 1;
    std::uint64_t snapshotOffset = 0;
    std::uint64_t compactedLogBytes = 0;
    std::uint64_t lastFrameOffset = 0;
    std::uint32_t lastFrameCrc32 = 0;
};

struct CompactedCommitResult
{
    bool succeeded = false;
    std::uint64_t finalLogBytes = 0;
    std::uint64_t appendedTailBytes = 0;
};

// The type-independent half of an append-only log collection: open read handle,
// cursor tracking, inter-process lock, framed appends, Phase-2 compaction swap,
// and durability syncing.
class LogFile
{
public:
    explicit LogFile(eacp::FilePath pathToUse);
    ~LogFile();

    LogFile(const LogFile&) = delete;
    LogFile& operator=(const LogFile&) = delete;

    const eacp::FilePath& filePath() const { return path; }
    std::shared_ptr<const LogFileReader> getActiveReader() const
    {
        return activeReader;
    }

    CatchUpInspection inspectForCatchUp();
    void markFrameApplied(const AppliedFrameRecord& record);
    void adoptRebuiltState(const RebuiltLogState& state);
    void reportCorruptFrame(const ByteText& reason);

    bool hasCorruptLine() const { return isCorrupt; }
    std::uint64_t getAppliedByteCount() const { return appliedByteCount; }
    std::int64_t getGeneration() const { return generation; }
    std::int64_t getNextCompactionGeneration() const;
    std::uint64_t getLastFrameOffset() const { return lastFrameOffset; }
    std::uint32_t getLastFrameCrc32() const { return lastFrameCrc32; }
    const FileStamp& getStampAtLastRead() const { return stampAtLastRead; }

    template <typename Action>
    bool whileHoldingLock(Action&& action)
    {
        return whileHoldingLockWithTimeout(lockTimeout,
                                           std::forward<Action>(action));
    }

    template <typename Action>
    bool whileHoldingLockWithTimeout(eacp::Time::MS timeout, Action&& action)
    {
        if (!createLockIfNeeded())
            return false;
        const auto held = eacp::IPC::ScopedLock {*lock, timeout};
        if (!held)
            return false;
        return std::forward<Action>(action)();
    }

    // Under the lock: refuses a corrupt log and truncates any torn tail.
    bool prepareForAppend();

    // Under the lock: appends one complete frame (starting with a log header if
    // the file does not exist yet).
    AppendFrameResult appendFrame(const FramePayloadSlice& slice);

    // Under the lock: copies frames appended after snapshotOffset onto
    // tempLogPath, atomically swaps both index and log, and updates state.
    CompactedCommitResult
        commitCompactedFiles(const CompactedCommitRequest& request);

    // After the lock is released: syncs now, later or never, as asked.
    bool syncAfterWrite(Durability durability);
    bool flush();

    LogActivity getActivity() const;

private:
    bool createLockIfNeeded();
    bool mustReadFromStart(bool isFirstRead,
                           const LogHeader& headerInFile,
                           std::uint64_t fileSize) const;
    void startFullRead(const HeaderLineResult& headerLine);
    CatchUpInspection buildInspectionForHeader(bool isFirstRead,
                                               const FileStamp& stamp,
                                               std::uint64_t fileSize,
                                               const HeaderLineResult& headerLine);
    CatchUpInspection resetToEmptyState(bool isFirstRead);
    void refreshActiveReader(const FileStamp& stamp);
    void reopenActiveReader();
    bool syncNow(bool ignoreMissingFile);
    bool syncParentDirectoryIfNeeded();

    // Generous lock wait so concurrent writers wait cleanly through Phase-2
    // compaction sync and rename without spurious failures.
    static constexpr auto lockTimeout = eacp::Time::MS {5000};

    eacp::FilePath path;
    LogFileAppender appender;
    std::unique_ptr<eacp::IPC::Lock> lock;
    std::shared_ptr<const LogFileReader> activeReader;
    std::uint64_t activeReaderFileId = 0;

    FileStamp stampAtLastRead;
    bool hasReadOnce = false;
    std::uint64_t appliedByteCount = 0;
    std::uint64_t lastFrameOffset = 0;
    std::uint32_t lastFrameCrc32 = 0;
    std::int64_t generation = 0;
    std::int64_t highestGenerationSeen = 0;
    bool isCorrupt = false;
    std::atomic<bool> needsParentDirectorySync {false};

    std::uint64_t fullReadCount = 0;
    std::uint64_t appliedLineCount = 0;
    std::atomic<std::uint64_t> syncCount {0};

    std::unique_ptr<PeriodicSyncWorker> periodicSync;
};
} // namespace detail
} // namespace emberstore
