#include "LogFile.h"

#include <eacp/Core/Utils/StdPath.h>

#include <algorithm>
#include <cstdio>
#include <filesystem>
#include <fstream>
#include <system_error>
#include <vector>

namespace emberstore::detail
{
namespace
{
namespace fs = std::filesystem;

struct TailCopySpec
{
    const LogFileReader* sourceReader = nullptr;
    eacp::FilePath destinationPath;
    std::uint64_t startOffset = 0;
    std::uint64_t byteCount = 0;
};

bool createParentDirectory(const eacp::FilePath& path)
{
    const auto directory = path.parentDirectory();
    if (directory.empty())
        return true;

    auto error = std::error_code {};
    fs::create_directories(eacp::toStdPath(directory), error);
    if (!error)
        return true;

    std::fprintf(stderr,
                 "emberstore: cannot create %s: %s\n",
                 directory.str().c_str(),
                 error.message().c_str());
    return false;
}

void removeFileQuietly(const eacp::FilePath& path)
{
    auto ignored = std::error_code {};
    fs::remove(eacp::toStdPath(path), ignored);
}

bool copyChunkToStream(const LogFileReader& sourceReader,
                       std::uint64_t offset,
                       std::span<std::byte> slice,
                       std::ofstream& output)
{
    if (sourceReader.readInto({offset, slice}) != slice.size())
        return false;
    output.write(reinterpret_cast<const char*>(slice.data()),
                 static_cast<std::streamsize>(slice.size()));
    return static_cast<bool>(output);
}

bool appendRawTailToTempLog(const TailCopySpec& spec)
{
    if (spec.byteCount == 0)
        return true;
    if (spec.sourceReader == nullptr || !spec.sourceReader->isOpen())
        return false;

    auto output = std::ofstream {eacp::toStdPath(spec.destinationPath),
                                 std::ios::binary | std::ios::app};
    if (!output.is_open())
        return false;

    auto buffer = std::vector<std::byte>(streamChunkBytes);
    auto copied = std::uint64_t {0};
    while (copied < spec.byteCount)
    {
        const auto chunk = static_cast<std::size_t>(
            std::min<std::uint64_t>(spec.byteCount - copied, buffer.size()));
        const auto slice = std::span<std::byte> {buffer.data(), chunk};
        if (!copyChunkToStream(
                *spec.sourceReader, spec.startOffset + copied, slice, output))
        {
            return false;
        }
        copied += chunk;
    }

    output.flush();
    const auto streamOk = static_cast<bool>(output);
    output.close();
    return streamOk && syncFileToDisk(spec.destinationPath);
}

bool replaceIndexAndLog(const CompactedCommitRequest& request,
                        const eacp::FilePath& logPath)
{
    const auto indexErr = replaceFile(request.tempIndexPath, request.finalIndexPath);
    if (indexErr)
    {
        std::fprintf(stderr,
                     "emberstore: cannot replace %s: %s\n",
                     request.finalIndexPath.str().c_str(),
                     indexErr.message().c_str());
        removeFileQuietly(request.tempIndexPath);
        removeFileQuietly(request.tempLogPath);
        return false;
    }

    const auto logErr = replaceFile(request.tempLogPath, logPath);
    if (logErr)
    {
        std::fprintf(stderr,
                     "emberstore: cannot replace %s: %s\n",
                     logPath.str().c_str(),
                     logErr.message().c_str());
        removeFileQuietly(request.tempLogPath);
        return false;
    }

    const auto directory = logPath.parentDirectory();
    if (!directory.empty())
        syncDirectoryToDisk(directory);
    return true;
}
} // namespace

LogFile::LogFile(eacp::FilePath pathToUse)
    : path(std::move(pathToUse))
    , appender(path)
{
}

LogFile::~LogFile() = default;

std::int64_t LogFile::getNextCompactionGeneration() const
{
    return std::max(generation, highestGenerationSeen) + 1;
}

bool LogFile::createLockIfNeeded()
{
    if (lock)
        return true;
    try
    {
        lock = std::make_unique<eacp::IPC::Lock>(path.str());
        return true;
    }
    catch (const eacp::IPC::Error& error)
    {
        std::fprintf(stderr,
                     "emberstore: cannot create the lock for %s: %s\n",
                     path.str().c_str(),
                     error.what());
        return false;
    }
}

void LogFile::reopenActiveReader()
{
    auto opened = std::make_shared<LogFileReader>(path);
    if (!opened->isOpen())
    {
        activeReader.reset();
        activeReaderFileId = 0;
        return;
    }
    activeReaderFileId = opened->getFileIdentity();
    activeReader = std::move(opened);
}

void LogFile::refreshActiveReader(const FileStamp& stamp)
{
    const auto needsReopen =
        !activeReader || !activeReader->isOpen() || stamp.fileId == 0
        || stamp.fileId != activeReaderFileId || stamp.size < appliedByteCount;
    if (needsReopen)
        reopenActiveReader();
}

CatchUpInspection LogFile::resetToEmptyState(bool isFirstRead)
{
    const auto hadNothing = !isFirstRead && appliedByteCount == 0 && !isCorrupt;
    activeReader.reset();
    activeReaderFileId = 0;
    appliedByteCount = 0;
    lastFrameOffset = 0;
    lastFrameCrc32 = 0;
    generation = 0;
    isCorrupt = false;

    auto result = CatchUpInspection {};
    result.kind = hadNothing ? CatchUpKind::Unchanged : CatchUpKind::Cleared;
    return result;
}

bool LogFile::mustReadFromStart(bool isFirstRead,
                                const LogHeader& headerInFile,
                                std::uint64_t fileSize) const
{
    if (isFirstRead || isCorrupt)
        return true;
    return headerInFile.generation != generation || fileSize < appliedByteCount;
}

void LogFile::startFullRead(const HeaderLineResult& headerLine)
{
    generation = headerLine.header.generation;
    highestGenerationSeen = std::max(highestGenerationSeen, generation);
    appliedByteCount = headerLine.byteCountWithNewline;
    lastFrameOffset = 0;
    lastFrameCrc32 = 0;
    isCorrupt = false;
    ++fullReadCount;
}

CatchUpInspection
    LogFile::buildInspectionForHeader(bool isFirstRead,
                                      const FileStamp& stamp,
                                      std::uint64_t fileSize,
                                      const HeaderLineResult& headerLine)
{
    auto inspection = CatchUpInspection {};
    inspection.reader = activeReader;
    inspection.stamp = stamp;
    inspection.fileSize = fileSize;
    inspection.headerByteCount = headerLine.byteCountWithNewline;
    inspection.generation = headerLine.header.generation;

    if (mustReadFromStart(isFirstRead, headerLine.header, fileSize))
    {
        startFullRead(headerLine);
        inspection.kind = CatchUpKind::FullReload;
        inspection.resumeOffset = headerLine.byteCountWithNewline;
        return inspection;
    }

    if (fileSize == appliedByteCount)
        return {};

    inspection.kind = CatchUpKind::Incremental;
    inspection.resumeOffset = appliedByteCount;
    return inspection;
}

CatchUpInspection LogFile::inspectForCatchUp()
{
    const auto stamp = stampFile(path);
    if (hasReadOnce && stamp == stampAtLastRead)
        return {};
    stampAtLastRead = stamp;
    const auto isFirstRead = !hasReadOnce;
    hasReadOnce = true;

    if (!stamp.exists)
        return resetToEmptyState(isFirstRead);

    refreshActiveReader(stamp);
    if (!activeReader || !activeReader->isOpen())
        return resetToEmptyState(isFirstRead);

    const auto fileSize = activeReader->getSize();
    const auto headerLine = readLogHeaderLine(*activeReader, {0, fileSize});
    if (headerLine.isTorn)
        return resetToEmptyState(isFirstRead);
    if (!headerLine.corruption.empty())
    {
        reportCorruptFrame({headerLine.corruption});
        auto corrupt = CatchUpInspection {};
        corrupt.kind = CatchUpKind::Corrupt;
        corrupt.corruptionReason = headerLine.corruption;
        return corrupt;
    }
    return buildInspectionForHeader(isFirstRead, stamp, fileSize, headerLine);
}

void LogFile::markFrameApplied(const AppliedFrameRecord& record)
{
    appliedByteCount = record.frameOffset + record.frameByteCount;
    lastFrameOffset = record.frameOffset;
    lastFrameCrc32 = record.frameCrc32;
    ++appliedLineCount;
}

void LogFile::adoptRebuiltState(const RebuiltLogState& state)
{
    appliedByteCount = state.validEndOffset;
    appliedLineCount += state.appliedFrameCount;
    lastFrameOffset = state.lastFrameOffset;
    lastFrameCrc32 = state.lastFrameCrc32;
}

void LogFile::reportCorruptFrame(const ByteText& reason)
{
    isCorrupt = true;
    std::fprintf(stderr,
                 "emberstore: log %s is corrupt at byte %llu (%.*s). Frames after "
                 "it are not read, and writes are refused until it is repaired.\n",
                 path.str().c_str(),
                 static_cast<unsigned long long>(appliedByteCount),
                 static_cast<int>(reason.text.size()),
                 reason.text.data());
}

bool LogFile::prepareForAppend()
{
    if (isCorrupt)
    {
        std::fprintf(stderr,
                     "emberstore: not writing to %s, which has a corrupt frame\n",
                     path.str().c_str());
        return false;
    }

    const auto stamp = stampFile(path);
    if (!stamp.exists || stamp.size <= appliedByteCount)
        return true;

    appender.closeFile();
    auto error = std::error_code {};
    fs::resize_file(eacp::toStdPath(path), appliedByteCount, error);
    if (error)
    {
        std::fprintf(stderr,
                     "emberstore: cannot cut the torn tail off %s: %s\n",
                     path.str().c_str(),
                     error.message().c_str());
        return false;
    }
    stampAtLastRead = stampFile(path);
    return true;
}

AppendFrameResult LogFile::appendFrame(const FramePayloadSlice& slice)
{
    auto result = AppendFrameResult {};
    const auto frameCrc = computeCrc32Text({slice.payload});
    const auto headerLine =
        makeFrameHeaderLine({slice.payload.size(), frameCrc, slice.recordCount, 0});

    auto bytes = std::string {};
    const auto isNewFile = appliedByteCount == 0;
    const auto newGeneration = highestGenerationSeen + 1;
    auto logHeaderByteCount = std::size_t {0};
    if (isNewFile)
    {
        if (!createParentDirectory(path))
            return result;
        bytes = makeLogHeaderLineForGeneration(newGeneration);
        logHeaderByteCount = bytes.size();
    }

    bytes.append(headerLine);
    bytes.append(slice.payload);
    if (!appender.appendBytes(bytes, appliedByteCount))
    {
        std::fprintf(
            stderr, "emberstore: failed appending to %s\n", path.str().c_str());
        return result;
    }

    if (isNewFile)
    {
        generation = newGeneration;
        highestGenerationSeen = newGeneration;
        appliedByteCount = logHeaderByteCount;
        needsParentDirectorySync.store(true, std::memory_order_relaxed);
    }

    const auto frameOffset = appliedByteCount;
    const auto frameBytes = headerLine.size() + slice.payload.size();
    markFrameApplied({frameOffset, frameBytes, frameCrc});
    stampAtLastRead = stampFile(path);
    hasReadOnce = true;
    refreshActiveReader(stampAtLastRead);

    result.succeeded = true;
    result.isNewFile = isNewFile;
    result.frameOffset = frameOffset;
    result.payloadOffset = frameOffset + headerLine.size();
    return result;
}

CompactedCommitResult
    LogFile::commitCompactedFiles(const CompactedCommitRequest& request)
{
    auto result = CompactedCommitResult {};
    if (!createParentDirectory(path))
        return result;

    const auto tailBytes = appliedByteCount > request.snapshotOffset
                               ? appliedByteCount - request.snapshotOffset
                               : 0;
    if (tailBytes > 0)
    {
        const auto tailSpec = TailCopySpec {activeReader.get(),
                                            request.tempLogPath,
                                            request.snapshotOffset,
                                            tailBytes};
        if (!appendRawTailToTempLog(tailSpec))
        {
            removeFileQuietly(request.tempIndexPath);
            removeFileQuietly(request.tempLogPath);
            return result;
        }
    }

    appender.closeFile();
    activeReader.reset();
    activeReaderFileId = 0;

    if (!replaceIndexAndLog(request, path))
    {
        reopenActiveReader();
        return result;
    }

    ++syncCount;
    needsParentDirectorySync.store(false, std::memory_order_relaxed);
    if (periodicSync)
        periodicSync->cancelRequest();

    generation = request.nextGeneration;
    highestGenerationSeen = std::max(highestGenerationSeen, request.nextGeneration);
    appliedByteCount = request.compactedLogBytes;
    lastFrameOffset = request.lastFrameOffset;
    lastFrameCrc32 = request.lastFrameCrc32;
    isCorrupt = false;
    stampAtLastRead = stampFile(path);
    hasReadOnce = true;
    reopenActiveReader();

    result.succeeded = true;
    result.finalLogBytes = request.compactedLogBytes + tailBytes;
    result.appendedTailBytes = tailBytes;
    return result;
}

bool LogFile::syncAfterWrite(Durability durability)
{
    if (durability == Durability::Durable)
        return syncNow(false);

    if (durability == Durability::DurableWithinInterval)
    {
        if (!periodicSync)
        {
            periodicSync = std::make_unique<PeriodicSyncWorker>(
                periodicSyncInterval, [this] { syncNow(true); });
        }
        periodicSync->requestSync();
    }
    return true;
}

bool LogFile::flush()
{
    if (periodicSync)
        periodicSync->cancelRequest();
    return syncNow(false);
}

bool LogFile::syncParentDirectoryIfNeeded()
{
    if (!needsParentDirectorySync.exchange(false, std::memory_order_relaxed))
        return true;
    const auto directory = path.parentDirectory();
    if (directory.empty())
        return true;
    return syncDirectoryToDisk(directory);
}

bool LogFile::syncNow(bool ignoreMissingFile)
{
    if (!stampFile(path).exists)
        return true;

    const auto status = syncFileToDiskWithStatus(path);
    if (status == DiskSyncStatus::FileNotFound && ignoreMissingFile)
        return true;
    if (status != DiskSyncStatus::Synced)
    {
        std::fprintf(stderr, "emberstore: failed syncing %s\n", path.str().c_str());
        return false;
    }
    if (!syncParentDirectoryIfNeeded())
    {
        std::fprintf(stderr,
                     "emberstore: failed syncing parent directory of %s\n",
                     path.str().c_str());
        return false;
    }
    ++syncCount;
    return true;
}

LogActivity LogFile::getActivity() const
{
    auto activity = LogActivity {};
    activity.fullReadCount = fullReadCount;
    activity.appliedLineCount = appliedLineCount;
    activity.syncCount = syncCount.load();
    activity.generation = generation;
    activity.hasCorruptLine = isCorrupt;
    return activity;
}
} // namespace emberstore::detail
