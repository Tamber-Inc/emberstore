// Tests for the indexed append-only log engine, secondary field queries,
// sidecar index recovery, CRC32/JSON validation, and concurrent thread safety.

#include "ContestFile.h"

#include <emberstore/Emberstore.h>

#include <NanoTest/NanoTest.h>

#include <algorithm>
#include <atomic>
#include <chrono>
#include <cstdint>
#include <filesystem>
#include <fstream>
#include <iterator>
#include <map>
#include <optional>
#include <stdexcept>
#include <string>
#include <thread>
#include <vector>

using namespace nano;
using namespace emberstore;

namespace
{
namespace fs = std::filesystem;

struct TempDir
{
    fs::path root;

    TempDir()
    {
        static std::atomic<int> counter {0};
        root = fs::temp_directory_path()
               / ("emberstore-indexed-test-" + std::to_string(counter.fetch_add(1)));
        fs::remove_all(root);
    }

    ~TempDir() { fs::remove_all(root); }

    std::string path() const { return root.string(); }
    fs::path logFile(const std::string& name) const
    {
        return root / (name + ".log");
    }
    fs::path indexFile(const std::string& name) const
    {
        return root / (name + ".idx");
    }
};

struct Track
{
    std::string filePath;
    std::string artist;
    std::optional<std::string> album;
    int bpm = 0;

    bool operator==(const Track&) const = default;

    MIRO_REFLECT(filePath, artist, album, bpm)
};

std::vector<IndexedField<Track>> makeTrackFields()
{
    return {
        indexedField("filePath", &Track::filePath),
        indexedField("artist", &Track::artist),
        indexedField("album", &Track::album),
        indexedField<Track>("bpmBucket",
                            [](const Track& t) -> std::string
                            { return std::to_string(t.bpm / 10 * 10); }),
    };
}

std::vector<IndexedField<Track>> makeCompactTrackFields()
{
    return {
        indexedField("filePath", &Track::filePath),
        indexedField("artist", &Track::artist),
    };
}

Database openLogDb(const TempDir& dir, Durability durability = Durability::Atomic)
{
    return Database {dir.path(), durability, Storage::AppendOnlyLog};
}

std::string readBytes(const fs::path& file)
{
    auto input = std::ifstream {file, std::ios::binary};
    return std::string {std::istreambuf_iterator<char> {input},
                        std::istreambuf_iterator<char> {}};
}

struct FileBytePayload
{
    fs::path file;
    std::string bytes;
};

void writeBytes(const FileBytePayload& payload)
{
    auto output = std::ofstream {payload.file, std::ios::binary | std::ios::trunc};
    output.write(payload.bytes.data(),
                 static_cast<std::streamsize>(payload.bytes.size()));
}

void appendBytes(const FileBytePayload& payload)
{
    auto output = std::ofstream {payload.file, std::ios::binary | std::ios::app};
    output.write(payload.bytes.data(),
                 static_cast<std::streamsize>(payload.bytes.size()));
}

constexpr auto truncationSeedBpm1 = 100;
constexpr auto truncationSeedBpm2 = 102;
constexpr auto truncationSeedBpm3 = 104;
constexpr auto truncationFrame1Bpm = 106;
constexpr auto truncationBatchNewBpm = 108;
constexpr auto truncationBatchOverwriteBpm = 110;
constexpr auto truncationPostWriteBpm = 199;

struct TruncationState
{
    std::map<std::string, Track> liveTracks;
    std::vector<std::string> absentIds;
    std::map<std::string, std::vector<std::string>> artistKeys;
    std::map<std::string, std::vector<std::string>> pathKeys;
};

struct TruncationFixture
{
    std::string logBytes;
    std::string idxBytes;
    std::size_t offsetAfterSeed = 0;
    std::size_t offsetAfterFrame1 = 0;
    std::size_t offsetAfterFrame2 = 0;
    std::size_t offsetAfterFrame3 = 0;
    TruncationState stateAfterSeed;
    TruncationState stateAfterFrame1;
    TruncationState stateAfterFrame2;
    TruncationState stateAfterFrame3;
};

struct LogCutCase
{
    const TruncationFixture* fixture = nullptr;
    std::size_t cutOffset = 0;
    bool includeOriginalIndex = false;
};

struct IndexCutCase
{
    const TruncationFixture* fixture = nullptr;
    std::size_t cutOffset = 0;
};

void populateExpectedStates(TruncationFixture& fixture)
{
    const auto t1V1 = Track {"/t1.wav", "Ada", std::nullopt, truncationSeedBpm1};
    const auto t2 = Track {"/t2.wav", "Ada", std::nullopt, truncationSeedBpm2};
    const auto t3 = Track {"/t3.wav", "Bo", std::nullopt, truncationSeedBpm3};
    const auto t4 = Track {"/t4.wav", "Cy", std::nullopt, truncationFrame1Bpm};
    const auto t5 = Track {"/t5.wav", "Ada", std::nullopt, truncationBatchNewBpm};
    const auto t1V2 =
        Track {"/t1b.wav", "Bo", std::nullopt, truncationBatchOverwriteBpm};

    fixture.stateAfterSeed = {
        {{"t1", t1V1}, {"t2", t2}, {"t3", t3}},
        {"t4", "t5"},
        {{"Ada", {"t1", "t2"}}, {"Bo", {"t3"}}, {"Cy", {}}},
        {{"/t1.wav", {"t1"}}, {"/t1b.wav", {}}, {"/t4.wav", {}}, {"/t5.wav", {}}},
    };
    fixture.stateAfterFrame1 = {
        {{"t1", t1V1}, {"t2", t2}, {"t3", t3}, {"t4", t4}},
        {"t5"},
        {{"Ada", {"t1", "t2"}}, {"Bo", {"t3"}}, {"Cy", {"t4"}}},
        {{"/t1.wav", {"t1"}},
         {"/t2.wav", {"t2"}},
         {"/t4.wav", {"t4"}},
         {"/t5.wav", {}}},
    };
    fixture.stateAfterFrame2 = {
        {{"t1", t1V1}, {"t3", t3}, {"t4", t4}},
        {"t2", "t5"},
        {{"Ada", {"t1"}}, {"Bo", {"t3"}}, {"Cy", {"t4"}}},
        {{"/t1.wav", {"t1"}}, {"/t2.wav", {}}, {"/t4.wav", {"t4"}}, {"/t5.wav", {}}},
    };
    fixture.stateAfterFrame3 = {
        {{"t1", t1V2}, {"t4", t4}, {"t5", t5}},
        {"t2", "t3"},
        {{"Ada", {"t5"}}, {"Bo", {"t1"}}, {"Cy", {"t4"}}},
        {{"/t1.wav", {}},
         {"/t1b.wav", {"t1"}},
         {"/t4.wav", {"t4"}},
         {"/t5.wav", {"t5"}}},
    };
}

TruncationFixture buildTruncationFixture()
{
    auto fixture = TruncationFixture {};
    populateExpectedStates(fixture);
    auto sourceDir = TempDir {};
    const auto logPath = sourceDir.logFile("tracks");
    {
        auto tracks = openLogDb(sourceDir).collection<Track>(
            "tracks", makeCompactTrackFields());
        check(tracks.set("t1", fixture.stateAfterSeed.liveTracks.at("t1")));
        check(tracks.set("t2", fixture.stateAfterSeed.liveTracks.at("t2")));
        check(tracks.set("t3", fixture.stateAfterSeed.liveTracks.at("t3")));
        fixture.offsetAfterSeed = static_cast<std::size_t>(fs::file_size(logPath));

        check(tracks.set("t4", fixture.stateAfterFrame1.liveTracks.at("t4")));
        fixture.offsetAfterFrame1 = static_cast<std::size_t>(fs::file_size(logPath));

        check(tracks.remove("t2"));
        fixture.offsetAfterFrame2 = static_cast<std::size_t>(fs::file_size(logPath));
    }
    {
        auto tx = TransactionalDatabase {
            sourceDir.path(), Durability::Atomic, Storage::AppendOnlyLog};
        auto& staged = tx.collection<Track>("tracks", makeCompactTrackFields());
        staged.set("t5", fixture.stateAfterFrame3.liveTracks.at("t5"));
        staged.set("t1", fixture.stateAfterFrame3.liveTracks.at("t1"));
        staged.remove("t3");
        check(tx.commit());
        check(staged.flush());
    }
    fixture.offsetAfterFrame3 = static_cast<std::size_t>(fs::file_size(logPath));
    fixture.logBytes = readBytes(logPath);
    fixture.idxBytes = readBytes(sourceDir.indexFile("tracks"));
    return fixture;
}

const TruncationState& selectExpectedStateForCut(const LogCutCase& testCase)
{
    if (testCase.cutOffset < testCase.fixture->offsetAfterFrame1)
        return testCase.fixture->stateAfterSeed;
    if (testCase.cutOffset < testCase.fixture->offsetAfterFrame2)
        return testCase.fixture->stateAfterFrame1;
    return testCase.fixture->stateAfterFrame2;
}

void verifyCollectionMatchesTruncationState(Collection<Track>& tracks,
                                            const TruncationState& expected)
{
    check(!tracks.logActivity()->hasCorruptLine);
    check(tracks.size() == expected.liveTracks.size());
    for (const auto& [id, expectedTrack]: expected.liveTracks)
    {
        const auto actual = tracks.get(id);
        check(actual.has_value() && *actual == expectedTrack);
    }
    for (const auto& absentId: expected.absentIds)
        check(!tracks.contains(absentId));
    for (const auto& [artist, expectedKeys]: expected.artistKeys)
        check(tracks.findKeysByField("artist", artist) == expectedKeys);
    for (const auto& [path, expectedKeys]: expected.pathKeys)
        check(tracks.findKeysByField("filePath", path) == expectedKeys);
}

void verifyLogCutRecoveryCase(const LogCutCase& testCase)
{
    auto caseDir = TempDir {};
    fs::create_directories(caseDir.root);
    writeBytes({caseDir.logFile("tracks"),
                testCase.fixture->logBytes.substr(0, testCase.cutOffset)});
    if (testCase.includeOriginalIndex)
        writeBytes({caseDir.indexFile("tracks"), testCase.fixture->idxBytes});

    const auto& expected = selectExpectedStateForCut(testCase);
    auto tracks =
        openLogDb(caseDir).collection<Track>("tracks", makeCompactTrackFields());
    verifyCollectionMatchesTruncationState(tracks, expected);

    const auto postTrack =
        Track {"/post.wav", "Zed", std::nullopt, truncationPostWriteBpm};
    check(tracks.set("post", postTrack));
    check(!tracks.logActivity()->hasCorruptLine);
    check(tracks.size() == expected.liveTracks.size() + 1);
    check(tracks.get("post") == std::optional {postTrack});
    check(tracks.findKeysByField("artist", "Zed")
          == std::vector<std::string> {"post"});
    check(tracks.findKeysByField("filePath", "/post.wav")
          == std::vector<std::string> {"post"});
}

void verifyIndexCutRecoveryCase(const IndexCutCase& testCase)
{
    auto caseDir = TempDir {};
    fs::create_directories(caseDir.root);
    writeBytes({caseDir.logFile("tracks"), testCase.fixture->logBytes});
    writeBytes({caseDir.indexFile("tracks"),
                testCase.fixture->idxBytes.substr(0, testCase.cutOffset)});

    auto tracks =
        openLogDb(caseDir).collection<Track>("tracks", makeCompactTrackFields());
    verifyCollectionMatchesTruncationState(tracks,
                                           testCase.fixture->stateAfterFrame3);
    check(fs::exists(caseDir.indexFile("tracks")));
    check(fs::file_size(caseDir.indexFile("tracks"))
          == testCase.fixture->idxBytes.size());
}

constexpr auto catalogueSeedCount = 3000;
constexpr auto catalogueHashBucketCount = 150;
constexpr auto catalogueTargetHashBucket = 42;
constexpr auto catalogueUntouchedHashBucket = 7;
constexpr auto catalogueDeltaOverwriteStartIndex = 1542;
constexpr auto catalogueDeltaOverwriteCount = 120;
constexpr auto catalogueDeltaRemoveCount = 20;
constexpr auto catalogueDeltaInsertCount = 90;
constexpr auto catalogueMovedIntoTargetStride = 3;
constexpr auto catalogueRemoveStride = 75;
constexpr auto catalogueInsertTargetStride = 5;
constexpr auto catalogueBaseRevision = 1;
constexpr auto catalogueUpdatedRevision = 2;
constexpr auto catalogueInsertedRevision = 3;
constexpr auto catalogueBankSize = 100;

struct FieldLookupExpectationSpec
{
    std::string fieldName;
    std::string targetValue;
};

struct CatalogueItemIdentity
{
    int index = 0;
};

std::string makeCatalogueKey(const CatalogueItemIdentity& item)
{
    return "item-" + std::to_string(item.index);
}

std::string makeCataloguePath(const CatalogueItemIdentity& item)
{
    return "/audio/bank-" + std::to_string(item.index / catalogueBankSize) + "/clip-"
           + std::to_string(item.index) + ".wav";
}

std::string makeCatalogueHash(const CatalogueItemIdentity& item)
{
    return "enc-" + std::to_string(item.index % catalogueHashBucketCount);
}

void seedCatalogueCollection(const TempDir& dir)
{
    auto tx = TransactionalDatabase {
        dir.path(), Durability::Atomic, Storage::AppendOnlyLog};
    auto& items = tx.collection<testing::IndexedContestItem>(
        "catalogue", testing::makeIndexedContestFields());
    for (auto i = 0; i < catalogueSeedCount; ++i)
    {
        items.set(
            makeCatalogueKey({i}),
            {makeCataloguePath({i}), makeCatalogueHash({i}), catalogueBaseRevision});
    }
    check(tx.commit());
    check(items.flush());
    check(fs::exists(dir.indexFile("catalogue")));
}

void applyCatalogueDeltaMutations(Collection<testing::IndexedContestItem>& items)
{
    const auto targetHash = makeCatalogueHash({catalogueTargetHashBucket});
    const auto alternateHash = "enc-alt";
    for (auto i = 0; i < catalogueDeltaOverwriteCount; ++i)
    {
        const auto targetIndex = catalogueDeltaOverwriteStartIndex + i;
        const auto isMovingIntoTarget = (i % catalogueMovedIntoTargetStride) == 1;
        const auto newHash = isMovingIntoTarget ? targetHash : alternateHash;
        const auto newPath =
            "/audio/updated/clip-" + std::to_string(targetIndex) + ".wav";
        check(items.set(makeCatalogueKey({targetIndex}),
                        {newPath, newHash, catalogueUpdatedRevision}));
    }
    for (auto i = 0; i < catalogueDeltaRemoveCount; ++i)
    {
        const auto removeIndex =
            (i * catalogueRemoveStride + catalogueTargetHashBucket)
            % catalogueSeedCount;
        check(items.remove(makeCatalogueKey({removeIndex})));
    }
    for (auto i = 0; i < catalogueDeltaInsertCount; ++i)
    {
        const auto newIndex = catalogueSeedCount + i;
        const auto hash = (i % catalogueInsertTargetStride) == 0
                              ? targetHash
                              : makeCatalogueHash({newIndex});
        check(items.set(
            makeCatalogueKey({newIndex}),
            {makeCataloguePath({newIndex}), hash, catalogueInsertedRevision}));
    }
}

void verifyFieldLookupMatchesLinearScan(
    Collection<testing::IndexedContestItem>& items,
    const FieldLookupExpectationSpec& spec)
{
    auto expectedKeys = std::vector<std::string> {};
    auto expectedEntries =
        std::vector<std::pair<std::string, testing::IndexedContestItem>> {};
    items.forEachDocument(
        [&](const std::string& id, const testing::IndexedContestItem& item)
        {
            const auto& candidateValue =
                spec.fieldName == "filePath" ? item.filePath : item.encoderHash;
            if (candidateValue == spec.targetValue)
            {
                expectedKeys.push_back(id);
                expectedEntries.emplace_back(id, item);
            }
        });
    std::sort(expectedKeys.begin(), expectedKeys.end());
    std::sort(expectedEntries.begin(),
              expectedEntries.end(),
              [](const auto& a, const auto& b) { return a.first < b.first; });

    check(items.findKeysByField(spec.fieldName, spec.targetValue) == expectedKeys);
    check(items.findEntriesByField(spec.fieldName, spec.targetValue)
          == expectedEntries);
}

void verifyAllCatalogueLookups(Collection<testing::IndexedContestItem>& items)
{
    const auto lookups = std::vector<FieldLookupExpectationSpec> {
        {"filePath", makeCataloguePath({catalogueSeedCount - 1})},
        {"filePath",
         "/audio/updated/clip-"
             + std::to_string(catalogueDeltaOverwriteStartIndex + 1) + ".wav"},
        {"filePath", makeCataloguePath({catalogueDeltaOverwriteStartIndex + 1})},
        {"filePath", makeCataloguePath({catalogueTargetHashBucket})},
        {"filePath", makeCataloguePath({catalogueSeedCount + 5})},
        {"encoderHash", makeCatalogueHash({catalogueTargetHashBucket})},
        {"encoderHash", makeCatalogueHash({catalogueUntouchedHashBucket})},
        {"encoderHash", "enc-alt"},
        {"encoderHash", "enc-missing"},
    };
    for (const auto& lookup: lookups)
        verifyFieldLookupMatchesLinearScan(items, lookup);
}

constexpr auto twoProcessSeedCount = 1500;
constexpr auto twoProcessSeedOverwriteCount = 500;
constexpr auto twoProcessHashBucketCount = 50;
constexpr auto twoProcessLiveWriteCount = 80;
constexpr auto twoProcessLiveHashBucketCount = 10;
constexpr auto twoProcessSeedRevision = 1;
constexpr auto twoProcessSeedOverwriteRevision = 10;
constexpr auto twoProcessLiveOverwriteRevision = 2;
constexpr auto twoProcessMinimumCompactions = 2;
constexpr auto twoProcessWritePause = std::chrono::milliseconds {5};

struct ContentionSeedItemSpec
{
    int index = 0;
    int revision = twoProcessSeedRevision;
};

std::string makeSeedKey(const ContentionSeedItemSpec& spec)
{
    return "seed-" + std::to_string(spec.index);
}

testing::IndexedContestItem makeSeedItem(const ContentionSeedItemSpec& spec)
{
    return {"/library/samples/studio-pack-001/drums/session-"
                + std::to_string(spec.index) + "/take-" + std::to_string(spec.index)
                + ".wav",
            "seed-hash-" + std::to_string(spec.index % twoProcessHashBucketCount),
            spec.revision};
}

void seedIndexedContentionCollection(const TempDir& dir)
{
    auto tx = TransactionalDatabase {
        dir.path(), Durability::Atomic, Storage::AppendOnlyLog};
    auto& items = tx.collection<testing::IndexedContestItem>(
        testing::indexedContestCollectionName, testing::makeIndexedContestFields());
    for (auto i = 0; i < twoProcessSeedCount; ++i)
        items.set(makeSeedKey({i}), makeSeedItem({i, twoProcessSeedRevision}));
    check(tx.commit());

    for (auto i = 0; i < twoProcessSeedOverwriteCount; ++i)
        items.set(makeSeedKey({i}),
                  makeSeedItem({i, twoProcessSeedOverwriteRevision}));
    check(tx.commit());
    check(items.flush());
}

struct LiveWriteStep
{
    int index = 0;
};

void runOneConcurrentIndexedStep(Collection<testing::IndexedContestItem>& items,
                                 const LiveWriteStep& step)
{
    const auto liveKey = "live-" + std::to_string(step.index);
    const auto livePath =
        "/live/session/track-" + std::to_string(step.index) + ".wav";
    const auto liveHash =
        "live-hash-" + std::to_string(step.index % twoProcessLiveHashBucketCount);
    const auto updatedSeedKey = makeSeedKey({step.index});
    const auto updatedSeedHash =
        "updated-hash-" + std::to_string(step.index % twoProcessLiveHashBucketCount);

    check(items.set(updatedSeedKey,
                    {"/updated/seed-" + std::to_string(step.index) + ".wav",
                     updatedSeedHash,
                     twoProcessLiveOverwriteRevision}));
    check(items.set(liveKey, {livePath, liveHash, step.index}));

    const auto readLive = items.get(liveKey);
    check(readLive.has_value() && readLive->revision == step.index
          && readLive->filePath == livePath);
    check(items.get(makeSeedKey({twoProcessSeedCount - 1})).has_value());
    check(items.findKeysByField("filePath", livePath)
          == std::vector<std::string> {liveKey});

    const auto matchingHashKeys = items.findKeysByField("encoderHash", liveHash);
    check(std::find(matchingHashKeys.begin(), matchingHashKeys.end(), liveKey)
          != matchingHashKeys.end());
}

struct CompactorReportText
{
    std::string text;
};

int parseCompactionCountFromReport(const CompactorReportText& report)
{
    const auto prefix = std::string {"compactions="};
    const auto pos = report.text.find(prefix);
    if (pos == std::string::npos)
        return 0;
    return std::stoi(report.text.substr(pos + prefix.size()));
}

void verifyReopenedIndexedContentionState(const TempDir& dir)
{
    auto reopened = openLogDb(dir).collection<testing::IndexedContestItem>(
        testing::indexedContestCollectionName, testing::makeIndexedContestFields());
    const auto expectedTotal =
        std::size_t {twoProcessSeedCount + twoProcessLiveWriteCount};
    check(reopened.size() == expectedTotal);
    check(!reopened.logActivity()->hasCorruptLine);

    for (auto i = 0; i < twoProcessLiveWriteCount; ++i)
    {
        const auto liveKey = "live-" + std::to_string(i);
        const auto livePath = "/live/session/track-" + std::to_string(i) + ".wav";
        const auto liveItem = reopened.get(liveKey);
        check(liveItem.has_value() && liveItem->revision == i
              && liveItem->filePath == livePath);
        check(reopened.findKeysByField("filePath", livePath)
              == std::vector<std::string> {liveKey});

        const auto updatedSeed = reopened.get(makeSeedKey({i}));
        check(updatedSeed.has_value()
              && updatedSeed->revision == twoProcessLiveOverwriteRevision);
    }

    const auto expectedPerBucket =
        std::size_t {twoProcessLiveWriteCount / twoProcessLiveHashBucketCount};
    for (auto bucket = 0; bucket < twoProcessLiveHashBucketCount; ++bucket)
    {
        const auto liveHash = "live-hash-" + std::to_string(bucket);
        const auto updatedHash = "updated-hash-" + std::to_string(bucket);
        check(reopened.findKeysByField("encoderHash", liveHash).size()
              == expectedPerBucket);
        check(reopened.findKeysByField("encoderHash", updatedHash).size()
              == expectedPerBucket);
    }
}
} // namespace

// --- Secondary fields, getMany, entries, forEachDocument ------------------

auto tIndexFilePathMatchesStorage =
    test("IndexedLog/indexFilePath is <name>.idx for AppendOnlyLog and nullopt for "
         "WholeFile") = []
{
    auto dir = TempDir {};
    auto whole = Database {dir.path()}.collection<Track>("tracks");
    check(!whole.indexFilePath().has_value());
    check(whole.set("t1", {"/a.wav", "Ada", std::nullopt, 120}));
    check(!fs::exists(dir.indexFile("tracks")));

    auto log = openLogDb(dir).collection<Track>("tracks", makeTrackFields());
    check(log.indexFilePath().has_value());
    check(fs::path {log.indexFilePath()->str()} == dir.indexFile("tracks"));
};

auto tSecondaryLookupsWorkAcrossDeltaCheckpointAndCompaction =
    test("IndexedLog/secondary lookups work in delta, after checkpoint, and after "
         "compaction") = []
{
    auto dir = TempDir {};
    {
        auto tracks = openLogDb(dir).collection<Track>("tracks", makeTrackFields());
        check(tracks.set("t1", {"/kick.wav", "Ada", "Drums", 124}));
        check(tracks.set("t2", {"/snare.wav", "Ada", std::nullopt, 128}));
        check(tracks.set("t3", {"/bass.wav", "Bo", "Low", 118}));

        // In-memory delta before checkpoint.
        check(tracks.findKeysByField("artist", "Ada")
              == std::vector<std::string> {"t1", "t2"});
        check(tracks.findKeysByField("album", "Drums")
              == std::vector<std::string> {"t1"});
        check(tracks.findKeysByField("bpmBucket", "120")
              == std::vector<std::string> {"t1", "t2"});

        // Overwrite moves t1 from Ada -> Cy and updates album.
        check(tracks.set("t1", {"/kick.wav", "Cy", "Kicks", 132}));
        check(tracks.findKeysByField("artist", "Ada")
              == std::vector<std::string> {"t2"});
        check(tracks.findKeysByField("artist", "Cy")
              == std::vector<std::string> {"t1"});
        check(tracks.findKeysByField("album", "Drums").empty());
        check(tracks.findKeysByField("bpmBucket", "130")
              == std::vector<std::string> {"t1"});

        // Remove t2 drops it from secondary lookups.
        check(tracks.remove("t2"));
        check(tracks.findKeysByField("artist", "Ada").empty());
        check(tracks.flush());
        check(fs::exists(dir.indexFile("tracks")));
    }

    // Reopen from .idx with zero tail replay.
    auto reopened = openLogDb(dir).collection<Track>("tracks", makeTrackFields());
    check(reopened.size() == 2);
    check(reopened.findKeysByField("artist", "Cy")
          == std::vector<std::string> {"t1"});
    const auto boEntries = reopened.findEntriesByField("artist", "Bo");
    check(boEntries.size() == 1);
    check(boEntries[0].first == "t3");
    check(boEntries[0].second.filePath == "/bass.wav");

    // Compact and verify secondary tables remapped cleanly.
    check(reopened.compact());
    check(reopened.findKeysByField("filePath", "/kick.wav")
          == std::vector<std::string> {"t1"});
    check(reopened.findKeysByField("artist", "Bo")
          == std::vector<std::string> {"t3"});

    auto afterCompact =
        openLogDb(dir).collection<Track>("tracks", makeTrackFields());
    check(afterCompact.findEntriesByField("album", "Kicks").size() == 1);
    check(afterCompact.findKeysByField("artist", "Ada").empty());
};

auto tUnknownAndDuplicateIndexedFieldsThrow = test(
    "IndexedLog/unknown field lookup and duplicate field registration throw") = []
{
    auto dir = TempDir {};
    auto threwDuplicate = false;
    try
    {
        auto fields = std::vector<IndexedField<Track>> {
            indexedField("artist", &Track::artist),
            indexedField("artist", &Track::filePath),
        };
        auto tracks = openLogDb(dir).collection<Track>("tracks", std::move(fields));
        (void) tracks;
    }
    catch (const std::invalid_argument&)
    {
        threwDuplicate = true;
    }
    check(threwDuplicate);

    auto tracks = openLogDb(dir).collection<Track>("tracks", makeTrackFields());
    auto threwUnknown = false;
    try
    {
        tracks.findKeysByField("nonexistent", "x");
    }
    catch (const std::invalid_argument&)
    {
        threwUnknown = true;
    }
    check(threwUnknown);
};

auto tGetManyEntriesForEachAndStagedQueries = test(
    "IndexedLog/getMany, entries, forEachDocument, and secondary queries respect "
    "staged changes on both storages") = []
{
    for (const auto storage: {Storage::WholeFile, Storage::AppendOnlyLog})
    {
        auto dir = TempDir {};
        {
            auto db = Database {dir.path(), Durability::Atomic, storage};
            auto tracks = db.collection<Track>("tracks", makeTrackFields());
            check(tracks.set("a", {"/a.wav", "Ada", std::nullopt, 120}));
            check(tracks.set("b", {"/b.wav", "Ada", std::nullopt, 125}));
            check(tracks.set("c", {"/c.wav", "Bo", std::nullopt, 130}));
        }

        auto tx = TransactionalDatabase {dir.path(), Durability::Atomic, storage};
        auto& tracks = tx.collection<Track>("tracks", makeTrackFields());
        tracks.set("b", {"/b2.wav", "Cy", std::nullopt, 140});
        tracks.remove("c");
        tracks.set("d", {"/d.wav", "Ada", std::nullopt, 122});

        const auto lookupIds = std::vector<std::string> {"a", "b", "c", "d", "z"};
        const auto batch = tracks.getMany(lookupIds);
        check(batch.size() == 3);
        check(batch.at("a").filePath == "/a.wav");
        check(batch.at("b").artist == "Cy");
        check(batch.at("d").artist == "Ada");

        check(tracks.findKeysByField("artist", "Ada")
              == std::vector<std::string> {"a", "d"});
        check(tracks.findKeysByField("artist", "Bo").empty());
        const auto cyEntries = tracks.findEntriesByField("artist", "Cy");
        check(cyEntries.size() == 1 && cyEntries[0].first == "b");

        auto visited = std::vector<std::string> {};
        tracks.forEachDocument([&](const std::string& id, const Track&)
                               { visited.push_back(id); });
        std::sort(visited.begin(), visited.end());
        check(visited == std::vector<std::string> {"a", "b", "d"});
        check(tracks.entries().size() == 3);
        check(tracks.size() == 3);

        check(tx.commit());
    }
};

// --- Index recovery & corruption detection --------------------------------

auto tIndexRebuildsWhenDeletedCorruptedOrSchemaChanged =
    test("IndexedLog/index auto-rebuilds when missing, header/block damaged, or "
         "schema changes") = []
{
    auto dir = TempDir {};
    {
        auto tracks = openLogDb(dir).collection<Track>("tracks", makeTrackFields());
        for (auto i = 0; i < 40; ++i)
        {
            const auto id = "track-" + std::to_string(i);
            check(tracks.set(id,
                             {"/path/" + std::to_string(i) + ".wav",
                              "artist-" + std::to_string(i % 5),
                              std::nullopt,
                              100 + i}));
        }
        check(tracks.flush());
    }

    // 1. Delete .idx -> auto-rebuilds on open.
    fs::remove(dir.indexFile("tracks"));
    check(!fs::exists(dir.indexFile("tracks")));
    {
        auto tracks = openLogDb(dir).collection<Track>("tracks", makeTrackFields());
        check(tracks.size() == 40);
        check(tracks.findKeysByField("artist", "artist-2").size() == 8);
        check(fs::exists(dir.indexFile("tracks")));
    }

    // 2. Corrupt header byte -> auto-rebuilds on open.
    {
        auto bytes = readBytes(dir.indexFile("tracks"));
        bytes[10] = static_cast<char>(bytes[10] ^ 0x5A);
        writeBytes({dir.indexFile("tracks"), bytes});
        auto tracks = openLogDb(dir).collection<Track>("tracks", makeTrackFields());
        check(tracks.get("track-7")->bpm == 107);
        check(tracks.findKeysByField("artist", "artist-0").size() == 8);
    }

    // 3. Corrupt a data block byte (header + footer remain intact!) -> block CRC
    // catches it on lookup and rebuilds .idx seamlessly.
    {
        auto bytes = readBytes(dir.indexFile("tracks"));
        constexpr auto insideTable0Offset = std::size_t {80};
        check(bytes.size() > insideTable0Offset);
        bytes[insideTable0Offset] ^= 0x5A;
        writeBytes({dir.indexFile("tracks"), bytes});

        auto tracks = openLogDb(dir).collection<Track>("tracks", makeTrackFields());
        check(tracks.get("track-15")->bpm == 115);
        check(tracks.findKeysByField("artist", "artist-3").size() == 8);
    }

    // 4. Schema change -> auto-rebuilds with the new field set.
    {
        auto singleField = std::vector<IndexedField<Track>> {
            indexedField("filePath", &Track::filePath),
        };
        auto tracks =
            openLogDb(dir).collection<Track>("tracks", std::move(singleField));
        check(tracks.findKeysByField("filePath", "/path/12.wav")
              == std::vector<std::string> {"track-12"});
    }
};

auto tZeroFilledTornTailAndShortAtPrefixAreRecovered = test(
    "IndexedLog/zero-filled power-cut tail and short @ prefix count as torn") = []
{
    auto dir = TempDir {};
    check(openLogDb(dir).collection<Track>("tracks").set(
        "t1", {"/a.wav", "Ada", std::nullopt, 120}));

    // Simulate a power cut that wrote a valid @ header + zero-filled payload at EOF.
    appendBytes({dir.logFile("tracks"),
                 std::string {"@32:deadbeef:1\n"} + std::string(32, '\0')});
    {
        auto tracks = openLogDb(dir).collection<Track>("tracks");
        check(tracks.size() == 1);
        check(!tracks.logActivity()->hasCorruptLine);
        check(tracks.set("t2", {"/b.wav", "Bo", std::nullopt, 130}));
    }

    // Short torn @ prefix without newline at EOF.
    appendBytes({dir.logFile("tracks"), "@19:01ab"});
    {
        auto tracks = openLogDb(dir).collection<Track>("tracks");
        check(tracks.size() == 2);
        check(!tracks.logActivity()->hasCorruptLine);
        check(tracks.set("t3", {"/c.wav", "Cy", std::nullopt, 140}));
    }

    auto finalRead = openLogDb(dir).collection<Track>("tracks");
    check(finalRead.size() == 3);
    check(finalRead.get("t3")->artist == "Cy");
};

auto tTypeMismatchedJsonInsideValidCrcFrameIsCorrupt = test(
    "IndexedLog/type-mismatched JSON inside a valid-CRC frame is reported corrupt") =
    []
{
    auto dir = TempDir {};
    check(openLogDb(dir).collection<Track>("tracks").set(
        "t1", {"/a.wav", "Ada", std::nullopt, 120}));

    // Append a valid-CRC frame whose JSON value is a JSON string, not a Track object.
    auto badPayload = std::string {};
    check(detail::appendSetRecord(badPayload, {"t2", R"("not-a-track")"}));
    appendBytes(
        {dir.logFile("tracks"), detail::wrapPayloadAsFrame({badPayload, 1})});

    auto tracks = openLogDb(dir).collection<Track>("tracks");
    check(tracks.contains("t1"));
    check(!tracks.contains("t2"));
    check(tracks.logActivity()->hasCorruptLine);
    check(!tracks.set("t3", {"/c.wav", "Cy", std::nullopt, 140}));
    check(!tracks.compact());
};

// --- Thread safety --------------------------------------------------------

auto tConcurrentThreadsShareSingleDocumentAndCollections =
    test("ThreadSafety/concurrent threads safely share Document, Collection, and "
         "TransactionalDatabase") = []
{
    auto dir = TempDir {};

    // 1. Concurrent Document<Track> readers + mutators.
    {
        auto doc = Database {dir.path(), Durability::Atomic}.document<Track>("doc");
        check(doc.write({"/init.wav", "Init", std::nullopt, 0}));

        constexpr auto threadCount = 4;
        constexpr auto opsPerThread = 25;
        auto threads = std::vector<std::thread> {};
        for (auto t = 0; t < threadCount; ++t)
        {
            threads.emplace_back(
                [&, t]
                {
                    for (auto i = 0; i < opsPerThread; ++i)
                    {
                        doc.mutate([](Track& value) { ++value.bpm; });
                        const auto snapshot = doc.read();
                        check(snapshot.bpm >= 0);
                        (void) t;
                    }
                });
        }
        for (auto& worker: threads)
            worker.join();
        check(doc.read().bpm == threadCount * opsPerThread);
    }

    // 2. Concurrent Collection<Track> (AppendOnlyLog) writers, readers, secondary
    // queries, and compactors running at the same time.
    {
        auto tracks = openLogDb(dir).collection<Track>("shared", makeTrackFields());
        constexpr auto writerThreads = 4;
        constexpr auto writesPerThread = 40;
        auto writersDone = std::atomic<bool> {false};
        auto threads = std::vector<std::thread> {};

        for (auto w = 0; w < writerThreads; ++w)
        {
            threads.emplace_back(
                [&, w]
                {
                    for (auto i = 0; i < writesPerThread; ++i)
                    {
                        const auto id =
                            "w" + std::to_string(w) + "-" + std::to_string(i);
                        check(tracks.set(id,
                                         {"/w/" + id + ".wav",
                                          "artist-" + std::to_string(w),
                                          std::nullopt,
                                          100 + i}));
                    }
                });
        }

        auto reader = std::thread {
            [&]
            {
                while (!writersDone.load())
                {
                    (void) tracks.size();
                    (void) tracks.findKeysByField("artist", "artist-0");
                    (void) tracks.get("w0-0");
                    auto count = std::size_t {0};
                    tracks.forEachDocument([&](const std::string&, const Track&)
                                           { ++count; });
                }
            }};

        auto compactor = std::thread {[&]
                                      {
                                          while (!writersDone.load())
                                              check(tracks.compact());
                                      }};

        for (auto& w: threads)
            w.join();
        writersDone.store(true);
        reader.join();
        compactor.join();

        const auto expected = std::size_t {writerThreads * writesPerThread};
        check(tracks.size() == expected);
        for (auto w = 0; w < writerThreads; ++w)
        {
            const auto matches =
                tracks.findKeysByField("artist", "artist-" + std::to_string(w));
            check(matches.size() == static_cast<std::size_t>(writesPerThread));
        }

        auto reopened =
            openLogDb(dir).collection<Track>("shared", makeTrackFields());
        check(reopened.size() == expected);
        check(!reopened.logActivity()->hasCorruptLine);
    }

    // 3. Concurrent TransactionalDatabase staging and commits.
    {
        auto tx = TransactionalDatabase {
            dir.path(), Durability::Atomic, Storage::AppendOnlyLog};
        auto& tracks = tx.collection<Track>("txtracks", makeTrackFields());
        auto threads = std::vector<std::thread> {};
        constexpr auto workers = 4;
        constexpr auto itemsPerWorker = 25;
        for (auto w = 0; w < workers; ++w)
        {
            threads.emplace_back(
                [&, w]
                {
                    for (auto i = 0; i < itemsPerWorker; ++i)
                    {
                        const auto id =
                            "tx-" + std::to_string(w) + "-" + std::to_string(i);
                        tracks.set(id, {"/tx/" + id, "tx", std::nullopt, i});
                    }
                    check(tx.commit());
                });
        }
        for (auto& w: threads)
            w.join();
        check(tx.commit());
        check(tracks.size() == std::size_t {workers * itemsPerWorker});
    }
};

// --- Byte-by-byte crash truncation (Req 8 & 9) ----------------------------

auto tByteByByteLogAndIndexTruncationRecovery =
    test("IndexedLog/every single byte truncation of the last three log frames or "
         "the sidecar index recovers cleanly") = []
{
    const auto fixture = buildTruncationFixture();
    check(fixture.offsetAfterSeed < fixture.offsetAfterFrame1);
    check(fixture.offsetAfterFrame1 < fixture.offsetAfterFrame2);
    check(fixture.offsetAfterFrame2 < fixture.offsetAfterFrame3);
    check(fixture.logBytes.size() == fixture.offsetAfterFrame3);
    check(!fixture.idxBytes.empty());

    for (auto cut = fixture.offsetAfterSeed; cut < fixture.offsetAfterFrame3; ++cut)
    {
        verifyLogCutRecoveryCase({&fixture, cut, true});
        verifyLogCutRecoveryCase({&fixture, cut, false});
    }

    for (auto cut = std::size_t {0}; cut < fixture.idxBytes.size(); ++cut)
        verifyIndexCutRecoveryCase({&fixture, cut});
};

// --- Secondary lookup vs linear scan (Req 4) ------------------------------

auto tSecondaryLookupsMatchLinearScanAcrossThousandsOfRecords = test(
    "IndexedLog/secondary lookups match linear forEachDocument scans across "
    "thousands of records, overwrites, removals, checkpoint, and compaction") = []
{
    auto dir = TempDir {};
    seedCatalogueCollection(dir);

    {
        auto items = openLogDb(dir).collection<testing::IndexedContestItem>(
            "catalogue", testing::makeIndexedContestFields());
        applyCatalogueDeltaMutations(items);
        verifyAllCatalogueLookups(items);
        check(items.flush());
    }

    {
        auto reopened = openLogDb(dir).collection<testing::IndexedContestItem>(
            "catalogue", testing::makeIndexedContestFields());
        verifyAllCatalogueLookups(reopened);
        check(reopened.compact());
    }

    auto afterCompact = openLogDb(dir).collection<testing::IndexedContestItem>(
        "catalogue", testing::makeIndexedContestFields());
    verifyAllCatalogueLookups(afterCompact);
    check(!afterCompact.logActivity()->hasCorruptLine);
};

// --- Two-process indexed compaction while reading & writing (Req 6 & 7) ---

auto tTwoProcessIndexedCompactionDuringReadsAndWrites =
    test("IndexedLog/a second process compacts an indexed log repeatedly while "
         "this process reads, queries secondary fields, and writes") = []
{
    auto dir = TempDir {};
    seedIndexedContentionCollection(dir);

    const auto expectedTotal =
        std::size_t {twoProcessSeedCount + twoProcessLiveWriteCount};
    auto compactor = testing::startIndexedLogCompactor({dir.path(), expectedTotal});
    check(compactor != nullptr);
    if (compactor == nullptr)
        return;

    {
        auto items = openLogDb(dir).collection<testing::IndexedContestItem>(
            testing::indexedContestCollectionName,
            testing::makeIndexedContestFields());
        for (auto i = 0; i < twoProcessLiveWriteCount; ++i)
        {
            runOneConcurrentIndexedStep(items, {i});
            std::this_thread::sleep_for(twoProcessWritePause);
        }
    }

    check(compactor->wait() == 0);
    const auto report = compactor->output();
    check(report.find("corrupt=0") != std::string::npos);
    check(parseCompactionCountFromReport({report}) >= twoProcessMinimumCompactions);

    verifyReopenedIndexedContentionState(dir);
};
