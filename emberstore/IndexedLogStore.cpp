#include "IndexedLogStore.h"

#include <algorithm>
#include <cstdio>

namespace emberstore::detail
{
IndexedLogStore::IndexedLogStore(eacp::FilePath pathToUse,
                                 IndexedLogSchema schemaToUse)
    : file(std::move(pathToUse))
    , indexPath(deriveIndexPath(file.filePath()))
    , schema(std::move(schemaToUse))
    , secondaryDelta(schema.secondaryFieldCount)
{
}

IndexedLogStore::~IndexedLogStore()
{
    const auto shouldCheckpoint =
        hasUncheckpointedOwnWrites && !file.hasCorruptLine();
    if (shouldCheckpoint && !primaryDelta.empty())
        checkpointDeltaToIndex(true);
}

void IndexedLogStore::clearInMemoryState()
{
    baseIndex.reset();
    primaryDelta.clear();
    unresolvedDeltaKeys.clear();
    for (auto& fieldMap: secondaryDelta)
        fieldMap.clear();
    liveCountDelta = 0;
    deltaLiveBytes = 0;
    hasUncheckpointedOwnWrites = false;
}

OpenIndexRequest
    IndexedLogStore::makeOpenIndexRequest(const IndexOpenContext& context) const
{
    auto req = OpenIndexRequest {};
    req.indexPath = indexPath;
    req.logReader = context.reader;
    req.logStamp = context.stamp;
    req.expectedGeneration = context.generation;
    req.expectedSchemaHash = schema.schemaHash;
    req.expectedTableCount =
        static_cast<std::uint16_t>(1 + schema.secondaryFieldCount);
    req.logSize = context.logSize;
    return req;
}

RebuildIndexResult
    IndexedLogStore::runIndexRebuild(const CatchUpInspection& inspection) const
{
    auto req = RebuildIndexRequest {};
    req.logReader = inspection.reader.get();
    req.indexPath = indexPath;
    req.logStamp = inspection.stamp;
    req.generation = inspection.generation;
    req.headerByteCount = inspection.headerByteCount;
    req.logSize = inspection.fileSize;
    req.schemaHash = schema.schemaHash;
    req.secondaryFieldCount = schema.secondaryFieldCount;
    req.validateRecordJson = schema.validateRecordJson;
    req.extractSecondaryHashes = schema.extractSecondaryHashes;
    return rebuildIndexFromLog(req);
}

bool IndexedLogStore::catchUpWithFile()
{
    const auto inspection = file.inspectForCatchUp();
    if (inspection.kind == CatchUpKind::Unchanged)
        return false;
    if (inspection.kind == CatchUpKind::Cleared
        || inspection.kind == CatchUpKind::Corrupt)
    {
        clearInMemoryState();
        return true;
    }
    if (inspection.kind == CatchUpKind::Incremental)
    {
        return replayTailFrames(
            {inspection.reader.get(), inspection.resumeOffset, inspection.fileSize});
    }
    return handleFullReload(inspection);
}

bool IndexedLogStore::adoptOpenedBaseIndex(const CatchUpInspection& inspection)
{
    baseIndex =
        LogIndex::openValidated(makeOpenIndexRequest({inspection.reader.get(),
                                                      inspection.stamp,
                                                      inspection.generation,
                                                      inspection.fileSize}));
    if (baseIndex == nullptr)
        return false;

    const auto& hdr = baseIndex->getHeader();
    const auto& anchor = baseIndex->getAnchor();
    file.adoptRebuiltState(
        {hdr.indexedLogBytes, 0, anchor.lastFrameOffset, anchor.lastFrameCrc32});
    replayTailFrames(
        {inspection.reader.get(), hdr.indexedLogBytes, inspection.fileSize});
    updateNextCompactionThreshold();
    return true;
}

void IndexedLogStore::recordCorruptPrefixAndReport(
    const CatchUpInspection& inspection, const RebuildIndexResult& rebuilt)
{
    if (rebuilt.validEndOffset > inspection.headerByteCount)
    {
        replayTailFrames({inspection.reader.get(),
                          inspection.headerByteCount,
                          rebuilt.validEndOffset});
    }
    file.reportCorruptFrame({rebuilt.corruptionReason});
}

void IndexedLogStore::applyRebuiltOrFallbackIndex(
    const CatchUpInspection& inspection)
{
    const auto rebuilt = runIndexRebuild(inspection);
    if (rebuilt.succeeded)
    {
        baseIndex = rebuilt.openedIndex;
        file.adoptRebuiltState({rebuilt.validEndOffset,
                                rebuilt.appliedFrameCount,
                                rebuilt.lastFrameOffset,
                                rebuilt.lastFrameCrc32});
        updateNextCompactionThreshold();
        return;
    }

    if (rebuilt.isCorrupt)
    {
        recordCorruptPrefixAndReport(inspection, rebuilt);
        return;
    }

    replayTailFrames(
        {inspection.reader.get(), inspection.headerByteCount, inspection.fileSize});
}

bool IndexedLogStore::handleFullReload(const CatchUpInspection& inspection)
{
    clearInMemoryState();
    nextCompactionCheckByteCount = minimumFileBytesBeforeCompaction;

    if (adoptOpenedBaseIndex(inspection))
        return true;
    if (inspection.fileSize <= inspection.headerByteCount)
        return true;

    applyRebuiltOrFallbackIndex(inspection);
    return true;
}

bool IndexedLogStore::forceRebuildIndexFromCurrentLog()
{
    const auto reader = file.getActiveReader();
    if (!reader || !reader->isOpen())
        return false;
    const auto fileSize = file.getAppliedByteCount();
    const auto headerLine = readLogHeaderLine(*reader, {0, fileSize});
    if (headerLine.isTorn || !headerLine.corruption.empty())
        return false;

    auto inspection = CatchUpInspection {};
    inspection.reader = reader;
    inspection.stamp = file.getStampAtLastRead();
    inspection.generation = headerLine.header.generation;
    inspection.headerByteCount = headerLine.byteCountWithNewline;
    inspection.fileSize = fileSize;

    const auto rebuilt = runIndexRebuild(inspection);
    if (!rebuilt.succeeded)
        return false;

    clearInMemoryState();
    baseIndex = rebuilt.openedIndex;
    updateNextCompactionThreshold();
    return true;
}

bool IndexedLogStore::decodeOneTailRecord(std::uint64_t payloadOffset,
                                          const ParsedRecord& record,
                                          DecodedTailRecord& outDecoded) const
{
    outDecoded = DecodedTailRecord {};
    outDecoded.id.assign(record.id);
    outDecoded.isSet = record.isSet;
    outDecoded.span =
        RecordSpan {payloadOffset + record.offsetInPayload, record.byteLength};
    if (!record.isSet)
        return true;

    if (schema.extractSecondaryHashes)
    {
        return schema.extractSecondaryHashes(
            record.json,
            [&](std::size_t fieldIdx, std::uint64_t hash)
            { outDecoded.secondaryHashes.emplace_back(fieldIdx, hash); });
    }
    if (schema.validateRecordJson)
        return schema.validateRecordJson(record.json);
    return true;
}

bool IndexedLogStore::decodeTailRecords(
    std::uint64_t payloadOffset,
    const std::vector<ParsedRecord>& parsedRecords,
    std::vector<DecodedTailRecord>& outBatch) const
{
    outBatch.clear();
    outBatch.reserve(parsedRecords.size());
    for (const auto& record: parsedRecords)
    {
        auto decoded = DecodedTailRecord {};
        if (!decodeOneTailRecord(payloadOffset, record, decoded))
            return false;
        outBatch.push_back(std::move(decoded));
    }
    return true;
}

IndexedLogStore::TailStepStatus
    IndexedLogStore::applyNextTailFrame(const TailReplayRange& range,
                                        std::uint64_t& offset,
                                        std::vector<ParsedRecord>& parsedRecords,
                                        std::vector<DecodedTailRecord>& decodedBatch)
{
    const auto frame = scanNextFrame(*range.reader, {offset, range.fileSize});
    if (frame.status == FrameScanStatus::EndOfFile
        || frame.status == FrameScanStatus::TornTail)
    {
        return TailStepStatus::Stopped;
    }
    if (frame.status == FrameScanStatus::Corrupt)
    {
        file.reportCorruptFrame({frame.corruptionReason});
        return TailStepStatus::Corrupt;
    }

    const auto payloadSlice =
        FramePayloadSlice {frame.payload, frame.header.recordCount};
    if (!parseAllFrameRecords(payloadSlice, parsedRecords)
        || !decodeTailRecords(frame.payloadOffset, parsedRecords, decodedBatch))
    {
        file.reportCorruptFrame(
            {"record inside valid frame failed verification or decoding"});
        return TailStepStatus::Corrupt;
    }

    applyDecodedTailBatch(decodedBatch);
    file.markFrameApplied(
        {frame.frameOffset, frame.frameByteCount, frame.header.crc32});
    offset = frame.frameOffset + frame.frameByteCount;
    return TailStepStatus::Applied;
}

bool IndexedLogStore::replayTailFrames(const TailReplayRange& range)
{
    auto appliedAny = false;
    auto offset = range.startOffset;
    auto parsedRecords = std::vector<ParsedRecord> {};
    auto decodedBatch = std::vector<DecodedTailRecord> {};

    while (offset < range.fileSize)
    {
        const auto step =
            applyNextTailFrame(range, offset, parsedRecords, decodedBatch);
        if (step == TailStepStatus::Stopped)
            break;
        if (step == TailStepStatus::Corrupt)
            return true;
        appliedAny = true;
    }

    if (primaryDelta.size() >= maxUnindexedDeltaEntries && !file.hasCorruptLine())
        checkpointDeltaToIndex(true);
    return appliedAny;
}

void IndexedLogStore::updateExistingDeltaEntry(LogDeltaEntry& entry,
                                               std::optional<RecordSpan> newSpan)
{
    const auto hadSpan = entry.span.has_value();
    if (hadSpan)
        deltaLiveBytes -= entry.span->byteLength;
    if (newSpan)
        deltaLiveBytes += newSpan->byteLength;

    if (entry.resolvedAgainstBase)
    {
        if (!hadSpan && newSpan)
            ++liveCountDelta;
        else if (hadSpan && !newSpan)
            --liveCountDelta;
    }
    entry.span = newSpan;
}

void IndexedLogStore::recordDeltaMutation(const ByteText& id,
                                          std::optional<RecordSpan> newSpan)
{
    const auto key = std::string {id.text};
    const auto existing = primaryDelta.find(key);
    if (existing != primaryDelta.end())
    {
        updateExistingDeltaEntry(existing->second, newSpan);
        return;
    }

    if (newSpan)
        deltaLiveBytes += newSpan->byteLength;
    if (baseIndex == nullptr)
    {
        primaryDelta.emplace(key, LogDeltaEntry {newSpan, true, false});
        if (newSpan)
            ++liveCountDelta;
        return;
    }

    primaryDelta.emplace(key, LogDeltaEntry {newSpan, false, false});
    unresolvedDeltaKeys.push_back(key);
}

void IndexedLogStore::applyDecodedTailBatch(
    const std::vector<DecodedTailRecord>& batch)
{
    for (const auto& item: batch)
    {
        recordDeltaMutation({item.id},
                            item.isSet ? std::optional {item.span} : std::nullopt);
        for (const auto& [fieldIdx, valHash]: item.secondaryHashes)
            secondaryDelta[fieldIdx][valHash].push_back(item.span);
    }
}

void IndexedLogStore::applyPreparedRecordsToDelta(
    const std::vector<PreparedRecordEntry>& records, std::uint64_t payloadOffset)
{
    for (const auto& record: records)
    {
        const auto span =
            RecordSpan {payloadOffset + record.offsetInPayload, record.byteLength};
        recordDeltaMutation({record.id},
                            record.isSet ? std::optional {span} : std::nullopt);
        for (const auto& [fieldIdx, valHash]: record.secondaryHashes)
            secondaryDelta[fieldIdx][valHash].push_back(span);
    }
}

std::vector<RecordSpan>
    IndexedLogStore::lookupBaseSpansWithRetry(const IndexLookupQuery& query)
{
    if (!baseIndex)
        return {};
    auto result = baseIndex->findCandidateSpans(query);
    if (!result.isIndexCorrupt)
        return std::move(result.spans);

    std::fprintf(stderr,
                 "emberstore: index %s had a corrupt block; rebuilding from %s\n",
                 indexPath.str().c_str(),
                 file.filePath().str().c_str());
    if (!forceRebuildIndexFromCurrentLog() || !baseIndex)
        return {};
    return baseIndex->findCandidateSpans(query).spans;
}

std::vector<std::uint64_t> IndexedLogStore::collectAllBaseSpansWithRetry()
{
    auto spans = std::vector<std::uint64_t> {};
    if (!baseIndex)
        return spans;

    spans.reserve(baseIndex->getHeader().liveRecordCount);
    const auto collectInto = [&](const IndexSlot& slot)
    {
        spans.push_back(slot.packedSpan);
        return true;
    };
    if (baseIndex->streamTableSlots(0, collectInto))
        return spans;

    spans.clear();
    if (!forceRebuildIndexFromCurrentLog() || !baseIndex)
        return spans;
    spans.reserve(baseIndex->getHeader().liveRecordCount);
    baseIndex->streamTableSlots(0, collectInto);
    return spans;
}

std::optional<std::string>
    IndexedLogStore::readJsonAtSpanIfIdMatches(const RecordSpan& span,
                                               const ByteText& expectedId)
{
    const auto reader = file.getActiveReader();
    if (!reader || !reader->isOpen())
        return std::nullopt;
    const auto raw = reader->readBytes(span.offset, span.byteLength);
    const auto parsed = parseRecordLine({raw});
    if (!parsed || !parsed->isSet)
    {
        file.reportCorruptFrame({"record CRC32 failed during read"});
        return std::nullopt;
    }
    if (parsed->id != expectedId.text)
        return std::nullopt;
    return std::string {parsed->json};
}

std::optional<std::string> IndexedLogStore::readBaseRecordJson(const ByteText& id)
{
    if (!baseIndex)
        return std::nullopt;
    const auto spans = lookupBaseSpansWithRetry({0, computeHash64(id)});
    for (const auto& span: spans)
    {
        if (auto json = readJsonAtSpanIfIdMatches(span, id))
            return json;
    }
    return std::nullopt;
}

std::optional<std::string> IndexedLogStore::readRecordJson(const ByteText& id)
{
    catchUpWithFile();
    const auto deltaIt = primaryDelta.find(std::string {id.text});
    if (deltaIt == primaryDelta.end())
        return readBaseRecordJson(id);
    if (!deltaIt->second.span)
        return std::nullopt;
    return readJsonAtSpanIfIdMatches(*deltaIt->second.span, id);
}

bool IndexedLogStore::containsInBaseIndex(const ByteText& id)
{
    if (!baseIndex)
        return false;
    const auto reader = file.getActiveReader();
    if (!reader || !reader->isOpen())
        return false;

    const auto spans = lookupBaseSpansWithRetry({0, computeHash64(id)});
    for (const auto& span: spans)
    {
        const auto raw = reader->readBytes(span.offset, span.byteLength);
        const auto parsed = parseRecordLine({raw});
        if (!parsed || !parsed->isSet)
        {
            file.reportCorruptFrame({"record CRC32 failed during lookup"});
            return false;
        }
        if (parsed->id == id.text)
            return true;
    }
    return false;
}

bool IndexedLogStore::containsKey(const ByteText& id)
{
    catchUpWithFile();
    const auto deltaIt = primaryDelta.find(std::string {id.text});
    if (deltaIt != primaryDelta.end())
        return deltaIt->second.span.has_value();
    return containsInBaseIndex(id);
}

void IndexedLogStore::resolveSingleDeltaKey(const std::string& key)
{
    const auto it = primaryDelta.find(key);
    if (it == primaryDelta.end() || it->second.resolvedAgainstBase)
        return;
    it->second.existedInBase = containsInBaseIndex({key});
    it->second.resolvedAgainstBase = true;
    if (it->second.span && !it->second.existedInBase)
        ++liveCountDelta;
    else if (!it->second.span && it->second.existedInBase)
        --liveCountDelta;
}

void IndexedLogStore::resolveUnresolvedDeltaKeys()
{
    for (const auto& key: unresolvedDeltaKeys)
        resolveSingleDeltaKey(key);
    unresolvedDeltaKeys.clear();
}

std::size_t IndexedLogStore::getLiveDocumentCount()
{
    catchUpWithFile();
    resolveUnresolvedDeltaKeys();
    const auto baseCount =
        baseIndex ? static_cast<std::int64_t>(baseIndex->getHeader().liveRecordCount)
                  : std::int64_t {0};
    const auto total = baseCount + liveCountDelta;
    return total > 0 ? static_cast<std::size_t>(total) : std::size_t {0};
}

void IndexedLogStore::appendLookupSpansForKey(const std::string& id,
                                              std::vector<SpanReadTarget>& outReads)
{
    const auto deltaIt = primaryDelta.find(id);
    if (deltaIt != primaryDelta.end())
    {
        if (deltaIt->second.span)
            outReads.push_back({*deltaIt->second.span, &id});
        return;
    }
    if (!baseIndex)
        return;
    const auto spans = lookupBaseSpansWithRetry({0, computeHash64({id})});
    for (const auto& span: spans)
        outReads.push_back({span, &id});
}

std::vector<IndexedLogStore::SpanReadTarget>
    IndexedLogStore::collectLookupReadsForIds(std::span<const std::string> ids)
{
    auto reads = std::vector<SpanReadTarget> {};
    reads.reserve(ids.size());
    for (const auto& id: ids)
        appendLookupSpansForKey(id, reads);
    return reads;
}

bool IndexedLogStore::visitOneBatchTarget(const LogFileReader& reader,
                                          const SpanReadTarget& target,
                                          const RecordViewVisitor& onRecord)
{
    const auto raw = reader.readBytes(target.span.offset, target.span.byteLength);
    const auto parsed = parseRecordLine({raw});
    if (!parsed || !parsed->isSet)
    {
        file.reportCorruptFrame({"record CRC32 failed during batch read"});
        return false;
    }
    if (parsed->id != *target.expectedId)
        return true;
    return onRecord({parsed->id, parsed->json});
}

void IndexedLogStore::readManyRecords(std::span<const std::string> ids,
                                      const RecordViewVisitor& onRecord)
{
    catchUpWithFile();
    const auto reader = file.getActiveReader();
    if (!reader || !reader->isOpen())
        return;

    auto reads = collectLookupReadsForIds(ids);
    std::sort(reads.begin(),
              reads.end(),
              [](const SpanReadTarget& a, const SpanReadTarget& b)
              { return a.span.offset < b.span.offset; });

    for (const auto& target: reads)
    {
        if (!visitOneBatchTarget(*reader, target, onRecord))
            return;
    }
}

bool IndexedLogStore::isCandidateLive(const SecondaryCandidateSpan& candidate,
                                      const ByteText& recordId) const
{
    const auto primaryIt = primaryDelta.find(std::string {recordId.text});
    if (candidate.fromBase)
        return primaryIt == primaryDelta.end();
    if (primaryIt == primaryDelta.end() || !primaryIt->second.span)
        return false;
    return *primaryIt->second.span == candidate.span;
}

void IndexedLogStore::appendBaseSecondaryCandidates(
    const SecondarySearchQuery& query,
    std::vector<SecondaryCandidateSpan>& outCandidates)
{
    if (!baseIndex)
        return;
    const auto baseSpans =
        lookupBaseSpansWithRetry({1 + query.fieldIndex, query.targetHash});
    for (const auto& span: baseSpans)
        outCandidates.push_back({span, true});
}

void IndexedLogStore::appendDeltaSecondaryCandidates(
    const SecondarySearchQuery& query,
    std::vector<SecondaryCandidateSpan>& outCandidates) const
{
    const auto deltaIt = secondaryDelta[query.fieldIndex].find(query.targetHash);
    if (deltaIt == secondaryDelta[query.fieldIndex].end())
        return;
    for (const auto& span: deltaIt->second)
        outCandidates.push_back({span, false});
}

std::vector<IndexedLogStore::SecondaryCandidateSpan>
    IndexedLogStore::collectSecondaryCandidateSpans(
        const SecondarySearchQuery& query)
{
    auto candidates = std::vector<SecondaryCandidateSpan> {};
    appendBaseSecondaryCandidates(query, candidates);
    appendDeltaSecondaryCandidates(query, candidates);

    std::sort(candidates.begin(),
              candidates.end(),
              [](const SecondaryCandidateSpan& a, const SecondaryCandidateSpan& b)
              { return a.span.offset < b.span.offset; });
    return candidates;
}

bool IndexedLogStore::visitOneSecondaryCandidate(
    const LogFileReader& reader,
    const SecondaryCandidateSpan& candidate,
    const RecordViewVisitor& onCandidate)
{
    const auto raw =
        reader.readBytes(candidate.span.offset, candidate.span.byteLength);
    const auto parsed = parseRecordLine({raw});
    if (!parsed || !parsed->isSet)
    {
        file.reportCorruptFrame({"record CRC32 failed during index search"});
        return false;
    }
    if (!isCandidateLive(candidate, {parsed->id}))
        return true;
    return onCandidate({parsed->id, parsed->json});
}

void IndexedLogStore::visitSecondaryCandidates(const SecondarySearchQuery& query,
                                               const RecordViewVisitor& onCandidate)
{
    catchUpWithFile();
    const auto reader = file.getActiveReader();
    if (!reader || !reader->isOpen())
        return;

    const auto candidates = collectSecondaryCandidateSpans(query);
    for (const auto& candidate: candidates)
    {
        if (!visitOneSecondaryCandidate(*reader, candidate, onCandidate))
            return;
    }
}

void IndexedLogStore::visitBaseSpansInOrder(
    SequentialLogBuffer& logBuffer,
    const std::vector<std::uint64_t>& baseSpans,
    const RecordViewVisitor& onRecord)
{
    for (const auto packed: baseSpans)
    {
        const auto raw = logBuffer.readSpan(unpackRecordSpan(packed));
        const auto parsed = raw ? parseRecordLine({*raw}) : std::nullopt;
        if (!parsed || !parsed->isSet)
        {
            file.reportCorruptFrame({"record failed verification during scan"});
            return;
        }
        if (primaryDelta.contains(std::string {parsed->id}))
            continue;
        if (!onRecord({parsed->id, parsed->json}))
            return;
    }
}

std::vector<std::uint64_t> IndexedLogStore::collectSortedLiveDeltaSpans() const
{
    auto deltaSpans = std::vector<std::uint64_t> {};
    deltaSpans.reserve(primaryDelta.size());
    for (const auto& [id, entry]: primaryDelta)
    {
        if (entry.span)
            deltaSpans.push_back(packRecordSpan(*entry.span));
    }
    std::sort(deltaSpans.begin(), deltaSpans.end());
    return deltaSpans;
}

void IndexedLogStore::visitDeltaSpansInOrder(SequentialLogBuffer& logBuffer,
                                             const RecordViewVisitor& onRecord)
{
    const auto deltaSpans = collectSortedLiveDeltaSpans();
    for (const auto packed: deltaSpans)
    {
        const auto raw = logBuffer.readSpan(unpackRecordSpan(packed));
        const auto parsed = raw ? parseRecordLine({*raw}) : std::nullopt;
        if (!parsed || !parsed->isSet)
        {
            file.reportCorruptFrame({"record failed verification during scan"});
            return;
        }
        if (!onRecord({parsed->id, parsed->json}))
            return;
    }
}

void IndexedLogStore::forEachLiveRecord(const RecordViewVisitor& onRecord)
{
    catchUpWithFile();
    const auto reader = file.getActiveReader();
    if (!reader || !reader->isOpen())
        return;

    auto baseSpans = collectAllBaseSpansWithRetry();
    std::sort(baseSpans.begin(), baseSpans.end());

    auto logBuffer = SequentialLogBuffer {*reader};
    visitBaseSpansInOrder(logBuffer, baseSpans, onRecord);
    if (!file.hasCorruptLine())
        visitDeltaSpansInOrder(logBuffer, onRecord);
}

void IndexedLogStore::reportCorruptRead(const ByteText& reason)
{
    file.reportCorruptFrame(reason);
}
} // namespace emberstore::detail
