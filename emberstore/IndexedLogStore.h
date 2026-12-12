#pragma once

#include "LogFile.h"
#include "LogIndex.h"

#include <atomic>
#include <cstddef>
#include <cstdint>
#include <functional>
#include <memory>
#include <mutex>
#include <optional>
#include <span>
#include <string>
#include <string_view>
#include <unordered_map>
#include <utility>
#include <vector>

namespace emberstore::detail
{
inline constexpr auto compactionFileToLiveByteRatio = std::uint64_t {2};
inline constexpr auto minimumFileBytesBeforeCompaction = std::uint64_t {1} << 20;
inline constexpr auto destructorCheckpointLockTimeout = eacp::Time::MS {50};
inline constexpr auto standardCheckpointLockTimeout = eacp::Time::MS {5000};

// Temporarily unlocks a unique_lock and always re-locks it when leaving scope.
class ScopedMutexUnlock
{
public:
    explicit ScopedMutexUnlock(std::unique_lock<std::recursive_mutex>& lockToRelease)
        : lock(lockToRelease)
    {
        if (lock.owns_lock())
            lock.unlock();
    }

    ~ScopedMutexUnlock()
    {
        if (!lock.owns_lock())
            lock.lock();
    }

    ScopedMutexUnlock(const ScopedMutexUnlock&) = delete;
    ScopedMutexUnlock& operator=(const ScopedMutexUnlock&) = delete;

private:
    std::unique_lock<std::recursive_mutex>& lock;
};

struct IndexedLogSchema
{
    std::uint64_t schemaHash = 0;
    std::uint16_t secondaryFieldCount = 0;
    RecordJsonValidator validateRecordJson;
    SecondaryExtractCallback extractSecondaryHashes;
};

struct PreparedRecordEntry
{
    std::string id;
    bool isSet = false;
    std::uint64_t offsetInPayload = 0;
    std::uint32_t byteLength = 0;
    std::vector<std::pair<std::size_t, std::uint64_t>> secondaryHashes;
};

struct PreparedBatchCommit
{
    std::string payload;
    std::vector<PreparedRecordEntry> records;
    Durability durability = Durability::Durable;
};

struct SecondarySearchQuery
{
    std::size_t fieldIndex = 0;
    std::uint64_t targetHash = 0;
};

struct RecordCallbackView
{
    std::string_view id;
    std::string_view json;
};

using RecordViewVisitor = std::function<bool(const RecordCallbackView&)>;

struct LogDeltaEntry
{
    std::optional<RecordSpan> span;
    bool resolvedAgainstBase = false;
    bool existedInBase = false;
};

struct CompactionSnapshotState
{
    std::int64_t baseGeneration = 0;
    std::uint64_t snapshotOffset = 0;
    std::shared_ptr<const LogFileReader> pinnedLogReader;
    std::shared_ptr<const LogIndex> pinnedBaseIndex;
    std::vector<std::string> ownedDeltaIds;
    CompactionPhase1Request request;
};

// Non-templated engine behind CollectionLog<T>. Manages the framed log file,
// validated sidecar block index, bounded in-memory delta, lazy size resolution,
// checkpoints, and two-phase streaming compaction.
class IndexedLogStore
{
public:
    IndexedLogStore(eacp::FilePath pathToUse, IndexedLogSchema schemaToUse);
    ~IndexedLogStore();

    IndexedLogStore(const IndexedLogStore&) = delete;
    IndexedLogStore& operator=(const IndexedLogStore&) = delete;

    bool catchUpWithFile();
    std::optional<std::string> readRecordJson(const ByteText& id);
    bool containsKey(const ByteText& id);
    std::size_t getLiveDocumentCount();
    void readManyRecords(std::span<const std::string> ids,
                         const RecordViewVisitor& onRecord);
    void visitSecondaryCandidates(const SecondarySearchQuery& query,
                                  const RecordViewVisitor& onCandidate);
    void forEachLiveRecord(const RecordViewVisitor& onRecord);

    bool applyPreparedBatch(const PreparedBatchCommit& batch,
                            std::unique_lock<std::recursive_mutex>& collectionLock);
    bool flush();
    bool compact(std::unique_lock<std::recursive_mutex>& collectionLock);
    void reportCorruptRead(const ByteText& reason);

    LogActivity getLogActivity() const { return file.getActivity(); }
    const eacp::FilePath& filePath() const { return file.filePath(); }
    const eacp::FilePath& indexFilePath() const { return indexPath; }

private:
    struct SpanReadTarget
    {
        RecordSpan span;
        const std::string* expectedId = nullptr;
    };

    struct SecondaryCandidateSpan
    {
        RecordSpan span;
        bool fromBase = false;
    };

    struct DecodedTailRecord
    {
        std::string id;
        bool isSet = false;
        RecordSpan span;
        std::vector<std::pair<std::size_t, std::uint64_t>> secondaryHashes;
    };

    struct IndexOpenContext
    {
        const LogFileReader* reader = nullptr;
        FileStamp stamp;
        std::int64_t generation = 0;
        std::uint64_t logSize = 0;
    };

    struct TailReplayRange
    {
        const LogFileReader* reader = nullptr;
        std::uint64_t startOffset = 0;
        std::uint64_t fileSize = 0;
    };

    void clearInMemoryState();
    OpenIndexRequest makeOpenIndexRequest(const IndexOpenContext& context) const;
    RebuildIndexResult runIndexRebuild(const CatchUpInspection& inspection) const;
    bool handleFullReload(const CatchUpInspection& inspection);
    bool forceRebuildIndexFromCurrentLog();
    bool replayTailFrames(const TailReplayRange& range);
    bool decodeOneTailRecord(std::uint64_t payloadOffset,
                             const ParsedRecord& record,
                             DecodedTailRecord& outDecoded) const;
    bool decodeTailRecords(std::uint64_t payloadOffset,
                           const std::vector<ParsedRecord>& parsedRecords,
                           std::vector<DecodedTailRecord>& outBatch) const;
    enum class TailStepStatus
    {
        Applied,
        Stopped,
        Corrupt,
    };
    TailStepStatus applyNextTailFrame(const TailReplayRange& range,
                                      std::uint64_t& offset,
                                      std::vector<ParsedRecord>& parsedRecords,
                                      std::vector<DecodedTailRecord>& decodedBatch);
    void applyDecodedTailBatch(const std::vector<DecodedTailRecord>& batch);
    void applyPreparedRecordsToDelta(const std::vector<PreparedRecordEntry>& records,
                                     std::uint64_t payloadOffset);
    void recordDeltaMutation(const ByteText& id, std::optional<RecordSpan> newSpan);
    void updateExistingDeltaEntry(LogDeltaEntry& entry,
                                  std::optional<RecordSpan> newSpan);
    void resolveUnresolvedDeltaKeys();
    bool containsInBaseIndex(const ByteText& id);
    std::optional<std::string> readJsonAtSpanIfIdMatches(const RecordSpan& span,
                                                         const ByteText& expectedId);
    std::optional<std::string> readBaseRecordJson(const ByteText& id);
    std::vector<RecordSpan> lookupBaseSpansWithRetry(const IndexLookupQuery& query);
    std::vector<std::uint64_t> collectAllBaseSpansWithRetry();
    std::vector<std::uint64_t> collectSortedLiveDeltaSpans() const;
    std::vector<SpanReadTarget>
        collectLookupReadsForIds(std::span<const std::string> ids);
    void appendBaseSecondaryCandidates(
        const SecondarySearchQuery& query,
        std::vector<SecondaryCandidateSpan>& outCandidates);
    void appendDeltaSecondaryCandidates(
        const SecondarySearchQuery& query,
        std::vector<SecondaryCandidateSpan>& outCandidates) const;
    std::vector<SecondaryCandidateSpan>
        collectSecondaryCandidateSpans(const SecondarySearchQuery& query);
    bool visitOneSecondaryCandidate(const LogFileReader& reader,
                                    const SecondaryCandidateSpan& candidate,
                                    const RecordViewVisitor& onCandidate);
    bool visitOneBatchTarget(const LogFileReader& reader,
                             const SpanReadTarget& target,
                             const RecordViewVisitor& onRecord);
    bool isCandidateLive(const SecondaryCandidateSpan& candidate,
                         const ByteText& recordId) const;
    void visitBaseSpansInOrder(SequentialLogBuffer& logBuffer,
                               const std::vector<std::uint64_t>& baseSpans,
                               const RecordViewVisitor& onRecord);
    void visitDeltaSpansInOrder(SequentialLogBuffer& logBuffer,
                                const RecordViewVisitor& onRecord);

    struct CheckpointReplaceSpec
    {
        eacp::FilePath tempIndexPath;
        std::int64_t snapshotGen = 0;
        std::uint64_t snapshotEnd = 0;
        eacp::Time::MS lockWait {0};
    };

    void collectDeltaEntriesForWrite(
        std::vector<std::string>& ownedIds,
        std::vector<DeltaPrimaryEntry>& outPrimary,
        std::vector<std::vector<DeltaSecondaryEntry>>& outSecondary) const;
    DeltaMergeRequest
        buildCheckpointMergeRequest(const LogFileReader* snapshotReader,
                                    const eacp::FilePath& tempIndexPath,
                                    std::vector<std::string>& ownedIds) const;
    void adoptCheckpointedIndex(const DeltaMergeRequest& mergeReq);
    bool checkpointDeltaToIndex(bool useShortLockTimeout);
    bool
        shouldReplaceDiskIndexForCheckpoint(const CheckpointReplaceSpec& spec) const;
    bool tryReplaceCheckpointedIndex(const CheckpointReplaceSpec& spec);
    CompactionSnapshotState captureCompactionSnapshot() const;
    bool finishCompactionPhase2(const CompactionSnapshotState& snapshot,
                                const CompactionPhase1Result& phase1);
    void reloadIndexAfterCompaction(const CompactionPhase1Result& phase1,
                                    const CompactedCommitResult& commitRes);
    struct PostWriteFlags
    {
        bool shouldCheckpoint = false;
        bool shouldAutoCompact = false;
    };

    void postWriteMaintenance(const PostWriteFlags& flags,
                              Durability durability,
                              std::unique_lock<std::recursive_mutex>& collectionLock,
                              bool& outCompacted);
    void updateNextCompactionThreshold();
    bool hasExceededAutoCompactionThreshold();
    bool adoptOpenedBaseIndex(const CatchUpInspection& inspection);
    void recordCorruptPrefixAndReport(const CatchUpInspection& inspection,
                                      const RebuildIndexResult& rebuilt);
    void applyRebuiltOrFallbackIndex(const CatchUpInspection& inspection);
    void appendLookupSpansForKey(const std::string& id,
                                 std::vector<SpanReadTarget>& outReads);
    void resolveSingleDeltaKey(const std::string& key);

    LogFile file;
    eacp::FilePath indexPath;
    IndexedLogSchema schema;

    std::shared_ptr<const LogIndex> baseIndex;
    std::unordered_map<std::string, LogDeltaEntry> primaryDelta;
    std::vector<std::string> unresolvedDeltaKeys;
    std::vector<std::unordered_map<std::uint64_t, std::vector<RecordSpan>>>
        secondaryDelta;
    std::int64_t liveCountDelta = 0;
    std::uint64_t deltaLiveBytes = 0;
    std::uint64_t nextCompactionCheckByteCount = minimumFileBytesBeforeCompaction;
    bool hasUncheckpointedOwnWrites = false;
    std::atomic<bool> isCompactingInProcess {false};
};
} // namespace emberstore::detail
