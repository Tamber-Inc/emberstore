#include "IndexedLogStore.h"

#include <eacp/Core/Utils/StdPath.h>

#include <algorithm>
#include <filesystem>
#include <system_error>
#include <thread>
#include <unordered_set>

namespace emberstore::detail
{
namespace
{
void removeFileQuietly(const eacp::FilePath& path)
{
    auto ignored = std::error_code {};
    std::filesystem::remove(eacp::toStdPath(path), ignored);
}

struct CompactionFlagGuard
{
    std::atomic<bool>& flag;
    ~CompactionFlagGuard() { flag.store(false, std::memory_order_release); }
};

void collectLiveSecondaryFieldEntries(
    const std::unordered_map<std::uint64_t, std::vector<RecordSpan>>& fieldMap,
    const std::unordered_set<std::uint64_t>& livePackedSpans,
    std::vector<DeltaSecondaryEntry>& outEntries)
{
    for (const auto& [valHash, spans]: fieldMap)
    {
        for (const auto& span: spans)
        {
            if (livePackedSpans.contains(packRecordSpan(span)))
                outEntries.push_back({valHash, span});
        }
    }
}
} // namespace

void IndexedLogStore::collectDeltaEntriesForWrite(
    std::vector<std::string>& ownedIds,
    std::vector<DeltaPrimaryEntry>& outPrimary,
    std::vector<std::vector<DeltaSecondaryEntry>>& outSecondary) const
{
    ownedIds.clear();
    ownedIds.reserve(primaryDelta.size());
    auto livePackedSpans = std::unordered_set<std::uint64_t> {};
    livePackedSpans.reserve(primaryDelta.size());

    for (const auto& [id, entry]: primaryDelta)
    {
        ownedIds.push_back(id);
        if (entry.span)
            livePackedSpans.insert(packRecordSpan(*entry.span));
    }

    outPrimary.clear();
    outPrimary.reserve(ownedIds.size());
    for (const auto& id: ownedIds)
    {
        const auto& entry = primaryDelta.at(id);
        outPrimary.push_back({computeHash64({id}), id, entry.span});
    }
    std::sort(outPrimary.begin(),
              outPrimary.end(),
              [](const DeltaPrimaryEntry& a, const DeltaPrimaryEntry& b)
              { return a.keyHash < b.keyHash; });

    outSecondary.assign(schema.secondaryFieldCount, {});
    for (auto fieldIdx = std::size_t {0}; fieldIdx < schema.secondaryFieldCount;
         ++fieldIdx)
    {
        collectLiveSecondaryFieldEntries(
            secondaryDelta[fieldIdx], livePackedSpans, outSecondary[fieldIdx]);
    }
}

bool IndexedLogStore::shouldReplaceDiskIndexForCheckpoint(
    const CheckpointReplaceSpec& spec) const
{
    const auto currentReader = LogFileReader {file.filePath()};
    if (!currentReader.isOpen())
        return false;
    const auto currentSize = currentReader.getSize();
    const auto hdr = readLogHeaderLine(currentReader, {0, currentSize});
    if (hdr.isTorn || !hdr.corruption.empty())
        return false;
    if (hdr.header.generation != spec.snapshotGen)
        return false;

    const auto existing =
        LogIndex::openValidated(makeOpenIndexRequest({&currentReader,
                                                      stampFile(file.filePath()),
                                                      spec.snapshotGen,
                                                      currentSize}));
    if (existing != nullptr
        && existing->getHeader().indexedLogBytes >= spec.snapshotEnd)
    {
        return false;
    }
    return true;
}

bool IndexedLogStore::tryReplaceCheckpointedIndex(const CheckpointReplaceSpec& spec)
{
    auto replaced = false;
    file.whileHoldingLockWithTimeout(
        spec.lockWait,
        [&]
        {
            if (!shouldReplaceDiskIndexForCheckpoint(spec))
                return false;
            if (replaceFile(spec.tempIndexPath, indexPath))
                return false;
            const auto dir = indexPath.parentDirectory();
            if (!dir.empty())
                syncDirectoryToDisk(dir);
            replaced = true;
            return true;
        });
    return replaced;
}

DeltaMergeRequest IndexedLogStore::buildCheckpointMergeRequest(
    const LogFileReader* snapshotReader,
    const eacp::FilePath& tempIndexPath,
    std::vector<std::string>& ownedIds) const
{
    auto mergeReq = DeltaMergeRequest {};
    mergeReq.logReader = snapshotReader;
    mergeReq.baseIndex = baseIndex.get();
    mergeReq.tempIndexPath = tempIndexPath;
    mergeReq.logStamp = file.getStampAtLastRead();
    mergeReq.generation = file.getGeneration();
    mergeReq.indexedLogBytes = file.getAppliedByteCount();
    mergeReq.lastFrameOffset = file.getLastFrameOffset();
    mergeReq.lastFrameCrc32 = file.getLastFrameCrc32();
    mergeReq.schemaHash = schema.schemaHash;
    mergeReq.secondaryFieldCount = schema.secondaryFieldCount;
    mergeReq.hasDeadRecordsInPrefix =
        baseIndex != nullptr && baseIndex->hasDeadRecordsInIndexedPrefix();
    collectDeltaEntriesForWrite(
        ownedIds, mergeReq.primaryEntries, mergeReq.secondaryEntries);
    return mergeReq;
}

void IndexedLogStore::adoptCheckpointedIndex(const DeltaMergeRequest& mergeReq)
{
    const auto opened =
        LogIndex::openValidated(makeOpenIndexRequest({mergeReq.logReader,
                                                      mergeReq.logStamp,
                                                      mergeReq.generation,
                                                      mergeReq.indexedLogBytes}));
    if (opened == nullptr)
        return;
    clearInMemoryState();
    baseIndex = opened;
    updateNextCompactionThreshold();
}

bool IndexedLogStore::checkpointDeltaToIndex(bool useShortLockTimeout)
{
    if (file.hasCorruptLine() || primaryDelta.empty())
        return true;

    const auto snapshotReader = file.getActiveReader();
    if (!snapshotReader || !snapshotReader->isOpen())
        return false;

    const auto tempIndexPath = makeUniqueTempPath({indexPath, "chk"});
    auto ownedIds = std::vector<std::string> {};
    const auto mergeReq =
        buildCheckpointMergeRequest(snapshotReader.get(), tempIndexPath, ownedIds);
    if (!mergeDeltaIntoIndex(mergeReq))
        return false;

    const auto lockWait = useShortLockTimeout ? destructorCheckpointLockTimeout
                                              : standardCheckpointLockTimeout;
    const auto replaceSpec = CheckpointReplaceSpec {
        tempIndexPath, mergeReq.generation, mergeReq.indexedLogBytes, lockWait};
    if (!tryReplaceCheckpointedIndex(replaceSpec))
    {
        removeFileQuietly(tempIndexPath);
        return false;
    }

    adoptCheckpointedIndex(mergeReq);
    return true;
}

CompactionSnapshotState IndexedLogStore::captureCompactionSnapshot() const
{
    auto snapshot = CompactionSnapshotState {};
    snapshot.baseGeneration = file.getGeneration();
    snapshot.snapshotOffset = file.getAppliedByteCount();
    snapshot.pinnedLogReader = file.getActiveReader();
    snapshot.pinnedBaseIndex = baseIndex;

    snapshot.request.logReader = snapshot.pinnedLogReader.get();
    snapshot.request.baseIndex = snapshot.pinnedBaseIndex.get();
    snapshot.request.tempLogPath = makeUniqueTempPath({file.filePath(), "compact"});
    snapshot.request.tempIndexPath = makeUniqueTempPath({indexPath, "compact"});
    snapshot.request.nextGeneration = file.getNextCompactionGeneration();
    snapshot.request.schemaHash = schema.schemaHash;
    snapshot.request.secondaryFieldCount = schema.secondaryFieldCount;
    collectDeltaEntriesForWrite(snapshot.ownedDeltaIds,
                                snapshot.request.primaryEntries,
                                snapshot.request.secondaryEntries);
    return snapshot;
}

void IndexedLogStore::reloadIndexAfterCompaction(
    const CompactionPhase1Result& phase1, const CompactedCommitResult& commitRes)
{
    clearInMemoryState();
    const auto newReader = file.getActiveReader();
    if (newReader && newReader->isOpen())
    {
        baseIndex =
            LogIndex::openValidated(makeOpenIndexRequest({newReader.get(),
                                                          file.getStampAtLastRead(),
                                                          file.getGeneration(),
                                                          commitRes.finalLogBytes}));
        if (commitRes.appendedTailBytes > 0)
        {
            replayTailFrames({newReader.get(),
                              phase1.compactedLogBytes,
                              commitRes.finalLogBytes});
        }
    }
    updateNextCompactionThreshold();
}

bool IndexedLogStore::finishCompactionPhase2(const CompactionSnapshotState& snapshot,
                                             const CompactionPhase1Result& phase1)
{
    const auto cleanupTemps = [&]
    {
        removeFileQuietly(snapshot.request.tempLogPath);
        removeFileQuietly(snapshot.request.tempIndexPath);
    };

    const auto committed = file.whileHoldingLock(
        [&]
        {
            catchUpWithFile();
            if (file.hasCorruptLine() || !file.prepareForAppend())
                return false;
            if (file.getGeneration() != snapshot.baseGeneration)
            {
                cleanupTemps();
                return true;
            }

            baseIndex.reset();
            auto commitReq = CompactedCommitRequest {};
            commitReq.tempLogPath = snapshot.request.tempLogPath;
            commitReq.tempIndexPath = snapshot.request.tempIndexPath;
            commitReq.finalIndexPath = indexPath;
            commitReq.nextGeneration = snapshot.request.nextGeneration;
            commitReq.snapshotOffset = snapshot.snapshotOffset;
            commitReq.compactedLogBytes = phase1.compactedLogBytes;
            commitReq.lastFrameOffset = phase1.lastFrameOffset;
            commitReq.lastFrameCrc32 = phase1.lastFrameCrc32;

            const auto commitRes = file.commitCompactedFiles(commitReq);
            if (!commitRes.succeeded)
                return false;
            reloadIndexAfterCompaction(phase1, commitRes);
            return true;
        });

    if (!committed)
        cleanupTemps();
    return committed;
}

void IndexedLogStore::postWriteMaintenance(
    const PostWriteFlags& flags,
    Durability durability,
    std::unique_lock<std::recursive_mutex>& collectionLock,
    bool& outCompacted)
{
    if (flags.shouldAutoCompact)
    {
        outCompacted = compact(collectionLock);
        return;
    }
    if (flags.shouldCheckpoint)
    {
        checkpointDeltaToIndex(false);
        if (hasExceededAutoCompactionThreshold())
            outCompacted = compact(collectionLock);
    }
    (void) durability;
}

bool IndexedLogStore::applyPreparedBatch(
    const PreparedBatchCommit& batch,
    std::unique_lock<std::recursive_mutex>& collectionLock)
{
    auto flags = PostWriteFlags {};
    const auto isWritten = file.whileHoldingLock(
        [&]
        {
            catchUpWithFile();
            if (!file.prepareForAppend())
                return false;
            const auto appended = file.appendFrame(
                {batch.payload, static_cast<std::uint32_t>(batch.records.size())});
            if (!appended.succeeded)
                return false;

            applyPreparedRecordsToDelta(batch.records, appended.payloadOffset);
            hasUncheckpointedOwnWrites = true;
            flags.shouldCheckpoint = primaryDelta.size() >= maxUnindexedDeltaEntries;
            flags.shouldAutoCompact = hasExceededAutoCompactionThreshold();
            return true;
        });

    if (!isWritten)
        return false;

    auto isCompacted = false;
    postWriteMaintenance(flags, batch.durability, collectionLock, isCompacted);
    if (!isCompacted)
        return file.syncAfterWrite(batch.durability);
    return true;
}

bool IndexedLogStore::flush()
{
    const auto synced = file.flush();
    const auto canCheckpoint =
        synced && hasUncheckpointedOwnWrites && !file.hasCorruptLine();
    if (canCheckpoint && !primaryDelta.empty())
        checkpointDeltaToIndex(false);
    return synced;
}

bool IndexedLogStore::compact(std::unique_lock<std::recursive_mutex>& collectionLock)
{
    while (isCompactingInProcess.exchange(true, std::memory_order_acq_rel))
    {
        const auto waitUnlock = ScopedMutexUnlock {collectionLock};
        std::this_thread::yield();
    }
    const auto clearFlag = CompactionFlagGuard {isCompactingInProcess};

    catchUpWithFile();
    if (file.hasCorruptLine())
        return false;

    auto snapshot = captureCompactionSnapshot();
    auto phase1 = CompactionPhase1Result {};
    {
        const auto phase1Unlock = ScopedMutexUnlock {collectionLock};
        phase1 = runCompactionPhase1(snapshot.request);
    }
    if (!phase1.succeeded)
        return false;

    return finishCompactionPhase2(snapshot, phase1);
}

void IndexedLogStore::updateNextCompactionThreshold()
{
    const auto baseLiveBytes =
        baseIndex ? baseIndex->getHeader().liveRecordBytes : std::uint64_t {0};
    const auto liveBytes = baseLiveBytes + deltaLiveBytes;
    nextCompactionCheckByteCount = std::max(
        minimumFileBytesBeforeCompaction, liveBytes * compactionFileToLiveByteRatio);
}

bool IndexedLogStore::hasExceededAutoCompactionThreshold()
{
    const auto fileBytes = file.getAppliedByteCount();
    if (fileBytes < nextCompactionCheckByteCount)
        return false;

    const auto baseLiveBytes =
        baseIndex ? baseIndex->getHeader().liveRecordBytes : std::uint64_t {0};
    const auto liveBytes = baseLiveBytes + deltaLiveBytes;
    const auto allowedBytes = liveBytes * compactionFileToLiveByteRatio;
    if (fileBytes > allowedBytes)
        return true;

    nextCompactionCheckByteCount =
        std::max(minimumFileBytesBeforeCompaction, allowedBytes);
    return false;
}
} // namespace emberstore::detail
