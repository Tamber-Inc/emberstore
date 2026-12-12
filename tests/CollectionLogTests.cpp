// Tests for collections kept as an append-only log: the file format, torn and
// corrupt lines, batches, compaction, durability, the watcher path, and real
// processes writing and reading one log at once.

#include "ContestFile.h"
#include <emberstore/Emberstore.h>

#include <eacp/Core/Threads/EventLoop.h>

#include <NanoTest/NanoTest.h>

#include <atomic>
#include <filesystem>
#include <fstream>
#include <iterator>
#include <map>
#include <memory>
#include <string>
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
               / ("emberstore-log-test-" + std::to_string(counter.fetch_add(1)));
        fs::remove_all(root);
    }

    ~TempDir() { fs::remove_all(root); }

    std::string path() const { return root.string(); }
    fs::path logFile(const std::string& name) const
    {
        return root / (name + ".log");
    }
};

struct Profile
{
    std::string name;
    int level = 0;

    MIRO_REFLECT(name, level)
};

Database openLogDatabase(const TempDir& dir,
                         Durability durability = Durability::Atomic)
{
    return Database {dir.path(), durability, Storage::AppendOnlyLog};
}

Collection<Profile> openUsers(const TempDir& dir,
                              Durability durability = Durability::Atomic)
{
    return openLogDatabase(dir, durability).collection<Profile>("users");
}

std::string readFileText(const fs::path& file)
{
    auto input = std::ifstream {file, std::ios::binary};
    return std::string {std::istreambuf_iterator<char> {input},
                        std::istreambuf_iterator<char> {}};
}

struct RawFileWrite
{
    fs::path file;
    std::string text;
};

void appendRawText(const RawFileWrite& write)
{
    auto output = std::ofstream {write.file, std::ios::binary | std::ios::app};
    output << write.text;
}

void writeRawText(const RawFileWrite& write)
{
    auto output = std::ofstream {write.file, std::ios::binary | std::ios::trunc};
    output << write.text;
}

// Every newline-terminated line, and the unterminated rest as a last entry.
std::vector<std::string> splitIntoLines(const std::string& text)
{
    auto lines = std::vector<std::string> {};
    auto start = std::size_t {0};
    for (auto end = text.find('\n'); end != std::string::npos;
         end = text.find('\n', start))
    {
        lines.push_back(text.substr(start, end - start));
        start = end + 1;
    }
    if (start < text.size())
        lines.push_back(text.substr(start));
    return lines;
}

bool endsWithNewline(const std::string& text)
{
    return !text.empty() && text.back() == '\n';
}

// How many set or remove records name each id, over every record line after
// the header (skipping @ frame headers).
std::map<std::string, int>
    countTimesEachIdIsWritten(const std::vector<std::string>& lines)
{
    auto timesEachIdIsWritten = std::map<std::string, int> {};
    for (auto index = std::size_t {1}; index < lines.size(); ++index)
    {
        if (lines[index].empty() || lines[index].front() == '@')
            continue;
        const auto recordLine = lines[index] + "\n";
        const auto record = detail::parseRecordLine({recordLine});
        check(record.has_value());
        if (record)
            ++timesEachIdIsWritten[std::string {record->id}];
    }
    return timesEachIdIsWritten;
}

Collection<int> openSharedLog(const TempDir& dir)
{
    return openLogDatabase(dir).collection<int>(testing::sharedLogCollectionName);
}

std::uint64_t getSyncCount(const Collection<Profile>& users)
{
    return users.logActivity()->syncCount;
}

// The framed batch for removing "ann" and setting {"cy": Cy, "di": Di}.
std::string makeBatchOfThreeOperations()
{
    auto payload = std::string {};
    detail::appendRemoveRecord(payload, {"ann"});
    detail::appendSetRecord(payload, {"cy", R"({"level":3,"name":"Cy"})"});
    detail::appendSetRecord(payload, {"di", R"({"level":4,"name":"Di"})"});
    return detail::wrapPayloadAsFrame({payload, 3});
}
} // namespace

// --- Format ---------------------------------------------------------------

auto tSetRemoveReopen =
    test("CollectionLog/sets and removes read back the same after reopening") = []
{
    auto dir = TempDir {};
    {
        auto users = openUsers(dir);
        check(users.set("ann", {"Ann", 1}));
        check(users.set("bo", {"Bo", 2}));
        check(users.set("ann", {"Ann", 5}));
        check(users.remove("bo"));
        check(users.doc("cy").set({"Cy", 3}));
    }

    auto reopened = openUsers(dir);
    check(reopened.size() == 2);
    check(reopened.get("ann")->level == 5);
    check(!reopened.contains("bo"));
    check(reopened.get("cy")->name == "Cy");
};

auto tLogFileSitsBesideTheJsonName = test(
    "CollectionLog/a log collection is <name>.log, a header and one line per write") =
    []
{
    auto dir = TempDir {};
    auto users = openUsers(dir);
    check(users.set("ann", {"Ann", 1}));
    check(users.remove("ann"));

    check(fs::exists(dir.logFile("users")));
    check(!fs::exists(dir.root / "users.json"));

    const auto text = readFileText(dir.logFile("users"));
    const auto lines = splitIntoLines(text);
    check(endsWithNewline(text));
    check(lines.size() == 5);
    check(lines[0] == R"({"format":"emberstore-log","generation":1,"version":2})");
    check(lines[1].starts_with('@') && lines[1].ends_with(":1"));
    const auto firstLine = lines[2] + "\n";
    const auto firstRecord = detail::parseRecordLine({firstLine});
    check(firstRecord.has_value() && firstRecord->isSet && firstRecord->id == "ann");
    check(lines[3].starts_with('@') && lines[3].ends_with(":1"));
    const auto secondLine = lines[4] + "\n";
    const auto secondRecord = detail::parseRecordLine({secondLine});
    check(secondRecord.has_value() && !secondRecord->isSet
          && secondRecord->id == "ann");
};

auto tWholeFileStaysTheDefault = test(
    "CollectionLog/a Database opened without a storage keeps whole JSON files") = []
{
    auto dir = TempDir {};
    auto users = Database {dir.path()}.collection<Profile>("users");
    check(users.set("ann", {"Ann", 1}));

    check(fs::exists(dir.root / "users.json"));
    check(!fs::exists(dir.logFile("users")));
    check(!users.logActivity().has_value());
};

// --- Torn and corrupt lines -------------------------------------------------

auto tTornLastLineIsIgnoredThenCut = test(
    "CollectionLog/a torn last line is ignored on read and cut by the next write") =
    []
{
    auto dir = TempDir {};
    check(openUsers(dir).set("ann", {"Ann", 1}));
    const auto tornLine = std::string {"@45:deadbeef:1\n+2:bo:12345678:{\"na"};
    appendRawText({dir.logFile("users"), tornLine});

    auto users = openUsers(dir);
    check(users.size() == 1);
    check(!users.contains("bo"));
    check(!users.logActivity()->hasCorruptLine);

    check(users.set("cy", {"Cy", 3}));

    const auto text = readFileText(dir.logFile("users"));
    check(endsWithNewline(text));
    check(text.find(tornLine) == std::string::npos);
    check(splitIntoLines(text).size() == 5);
    check(openUsers(dir).size() == 2);
};

auto tUnparsableLastLineIsTorn = test(
    "CollectionLog/a last line that ends in a newline but does not parse counts as torn") =
    []
{
    auto dir = TempDir {};
    check(openUsers(dir).set("ann", {"Ann", 1}));
    appendRawText({dir.logFile("users"), "@14:deadbeef:1\n+2:bo:000000\n"});

    auto users = openUsers(dir);
    check(users.size() == 1);
    check(!users.logActivity()->hasCorruptLine);
    check(users.set("cy", {"Cy", 3}));
    check(splitIntoLines(readFileText(dir.logFile("users"))).size() == 5);
};

auto tCorruptMiddleLineIsReported = test(
    "CollectionLog/a corrupt line before the last is reported and blocks writes") =
    []
{
    auto dir = TempDir {};
    {
        auto users = openUsers(dir);
        check(users.set("ann", {"Ann", 1}));
        check(users.set("bo", {"Bo", 2}));
    }
    const auto lines = splitIntoLines(readFileText(dir.logFile("users")));
    const auto header = lines[0] + "\n";
    const auto firstFrame = lines[1] + "\n" + lines[2] + "\n";
    const auto secondFrame = lines[3] + "\n" + lines[4] + "\n";
    writeRawText(
        {dir.logFile("users"), header + firstFrame + "not json\n" + secondFrame});

    auto users = openUsers(dir);
    check(users.contains("ann"));
    check(!users.contains("bo")); // nothing after the corrupt line is applied
    check(users.logActivity()->hasCorruptLine);
    check(!users.set("cy", {"Cy", 3}));
    check(!users.compact());

    // Repairing the file by hand clears it on the next read.
    writeRawText({dir.logFile("users"), header + firstFrame + secondFrame});
    check(users.contains("bo"));
    check(!users.logActivity()->hasCorruptLine);
    check(users.set("cy", {"Cy", 3}));
};

auto tUnknownHeaderIsReported =
    test("CollectionLog/a first line that is not a log header is reported") = []
{
    auto dir = TempDir {};
    fs::create_directories(dir.root);
    writeRawText({dir.logFile("users"), "{\"something\":\"else\"}\n[]\n"});

    auto users = openUsers(dir);
    check(users.empty());
    check(users.logActivity()->hasCorruptLine);
    check(!users.set("ann", {"Ann", 1}));
};

// --- Batches ----------------------------------------------------------------

auto tCommitAppendsOneLine = test(
    "CollectionLog/a TransactionalDatabase commit appends all its changes as one line") =
    []
{
    auto dir = TempDir {};
    check(openUsers(dir).set("ann", {"Ann", 1}));

    auto db = TransactionalDatabase {
        dir.path(), Durability::Atomic, Storage::AppendOnlyLog};
    auto& users = db.collection<Profile>("users");
    users.remove("ann");
    users.set("cy", {"Cy", 3});
    users.set("di", {"Di", 4});
    check(db.commit());

    const auto text = readFileText(dir.logFile("users"));
    const auto lines = splitIntoLines(text);
    check(lines.size() == 7);
    const auto expectedBatch = makeBatchOfThreeOperations();
    check(text.ends_with(expectedBatch));

    auto reopened = openUsers(dir);
    check(reopened.size() == 2);
    check(!reopened.contains("ann"));
    check(reopened.get("di")->level == 4);
};

auto tTornBatchAppliesNothing = test(
    "CollectionLog/a batch whose line is torn applies none of its operations") = []
{
    auto dir = TempDir {};
    check(openUsers(dir).set("ann", {"Ann", 1}));
    const auto batchFrame = makeBatchOfThreeOperations();
    const auto splitPoint = batchFrame.size() - 2;
    appendRawText({dir.logFile("users"), batchFrame.substr(0, splitPoint)});

    auto users = openUsers(dir);
    check(users.size() == 1);
    check(users.contains("ann"));
    check(!users.contains("cy"));
    check(!users.contains("di"));

    appendRawText({dir.logFile("users"), batchFrame.substr(splitPoint)});
    check(users.size() == 2); // completed by hand, the batch applies whole
    check(!users.contains("ann"));
};

// --- Readers --------------------------------------------------------------

auto tSecondInstanceReadsOnlyNewLines = test(
    "CollectionLog/another instance applies only the new lines on a plain read") = []
{
    auto dir = TempDir {};
    auto writer = openUsers(dir);
    auto reader = openUsers(dir);
    check(writer.set("ann", {"Ann", 1}));
    check(reader.size() == 1);

    check(writer.set("bo", {"Bo", 2}));
    check(writer.set("cy", {"Cy", 3}));
    check(reader.get("cy")->level == 3);

    const auto activity = *reader.logActivity();
    check(activity.fullReadCount == 1);
    check(activity.appliedLineCount == 3);
};

auto tWatcherAppliesAnotherInstancesWrite = test(
    "CollectionLog/the file watcher catches up on another instance's write") = []
{
    auto dir = TempDir {};
    auto writer = openUsers(dir);
    check(writer.set("ann", {"Ann", 1}));

    auto reader = openUsers(dir);
    auto externalChangeCount = 0;
    reader.watchForExternalChanges([&] { ++externalChangeCount; });
    eacp::Threads::runEventLoopFor(eacp::Time::MS {300});

    check(writer.set("bo", {"Bo", 2}));
    check(eacp::Threads::runEventLoopUntil([&] { return externalChangeCount > 0; },
                                           eacp::Time::MS {5000}));

    const auto activity = *reader.logActivity();
    check(activity.fullReadCount == 1);
    check(activity.appliedLineCount == 2);
    check(reader.contains("bo"));
};

auto tOwnWriteDoesNotNotify =
    test("CollectionLog/an instance's own write does not call its watcher") = []
{
    auto dir = TempDir {};
    auto users = openUsers(dir);
    check(users.set("ann", {"Ann", 1}));
    auto externalChangeCount = 0;
    users.watchForExternalChanges([&] { ++externalChangeCount; });
    eacp::Threads::runEventLoopFor(eacp::Time::MS {300});

    check(users.set("bo", {"Bo", 2}));
    eacp::Threads::runEventLoopFor(eacp::Time::MS {500});
    check(externalChangeCount == 0);
};

// --- Compaction -------------------------------------------------------------

auto tCompactionKeepsContentsAndShrinks =
    test("CollectionLog/compaction keeps the contents, shrinks the file and another "
         "instance reloads once") = []
{
    auto dir = TempDir {};
    auto users = openUsers(dir);
    constexpr auto overwriteCount = 50;
    for (auto level = 0; level < overwriteCount; ++level)
    {
        check(users.set("ann", {"Ann", level}));
        check(users.set("bo", {"Bo", level}));
    }
    check(users.remove("bo"));
    check(users.set("cy", {"Cy", 3}));

    auto other = openUsers(dir);
    const auto idsBefore = other.ids();
    const auto sizeBefore = fs::file_size(dir.logFile("users"));
    const auto generationBefore = users.logActivity()->generation;

    check(users.compact());

    check(users.logActivity()->generation == generationBefore + 1);
    check(fs::file_size(dir.logFile("users")) < sizeBefore);
    check(splitIntoLines(readFileText(dir.logFile("users"))).size() == 4);
    check(users.ids() == idsBefore);

    check(other.ids() == idsBefore);
    check(other.get("ann")->level == overwriteCount - 1);
    check(other.logActivity()->fullReadCount == 2);
    check(other.logActivity()->generation == generationBefore + 1);

    check(other.set("di", {"Di", 4}));
    check(users.contains("di"));
    check(users.logActivity()->fullReadCount == 0); // it wrote the file it reads
};

auto tCompactionHappensByItself = test(
    "CollectionLog/overwriting one document past the threshold compacts the log") =
    []
{
    auto dir = TempDir {};
    auto users = openUsers(dir);
    constexpr auto paddingByteCount = std::size_t {4096};
    constexpr auto overwritesPastOneMebibyte = 400;
    const auto padding = std::string(paddingByteCount, 'x');
    for (auto level = 0; level < overwritesPastOneMebibyte; ++level)
        check(users.set("ann", {padding, level}));

    check(users.logActivity()->generation > 1);
    check(fs::file_size(dir.logFile("users"))
          < detail::minimumFileBytesBeforeCompaction);
    check(openUsers(dir).get("ann")->level == overwritesPastOneMebibyte - 1);
};

// --- Durability -------------------------------------------------------------

auto tDurableDefaultSyncsEachWrite =
    test("CollectionLog/a log opened Durable syncs before each write returns") = []
{
    auto dir = TempDir {};
    auto users = openUsers(dir, Durability::Durable);
    check(users.set("ann", {"Ann", 1}));
    check(getSyncCount(users) == 1);
    check(users.remove("ann"));
    check(getSyncCount(users) == 2);
};

auto tPerWriteDurabilityOverridesDefault =
    test("CollectionLog/a write's own durability overrides the default") = []
{
    auto dir = TempDir {};
    auto atomicByDefault = openUsers(dir, Durability::Atomic);
    check(atomicByDefault.set("ann", {"Ann", 1}));
    check(getSyncCount(atomicByDefault) == 0);
    check(atomicByDefault.set("bo", {"Bo", 2}, Durability::Durable));
    check(getSyncCount(atomicByDefault) == 1);
    check(atomicByDefault.doc("bo").remove(Durability::Durable));
    check(getSyncCount(atomicByDefault) == 2);

    auto durableByDefault = openUsers(dir, Durability::Durable);
    check(durableByDefault.set("cy", {"Cy", 3}, Durability::Atomic));
    check(getSyncCount(durableByDefault) == 0);
};

auto tFlushSyncsNow =
    test("CollectionLog/flush syncs writes that were not synced") = []
{
    auto dir = TempDir {};
    auto users = openUsers(dir, Durability::Atomic);
    check(users.set("ann", {"Ann", 1}));
    check(users.set("bo", {"Bo", 2}));
    check(getSyncCount(users) == 0);
    check(users.flush());
    check(getSyncCount(users) == 1);
};

auto tCompactionAlwaysSyncs =
    test("CollectionLog/compaction syncs even when writes never do") = []
{
    auto dir = TempDir {};
    auto users = openUsers(dir, Durability::Atomic);
    check(users.set("ann", {"Ann", 1}));
    check(users.compact());
    check(getSyncCount(users) == 1);
};

auto tPeriodicSyncNeedsNoFurtherWrite = test(
    "CollectionLog/DurableWithinInterval syncs after the interval with no further "
    "write") = []
{
    auto dir = TempDir {};
    auto users = openUsers(dir, Durability::DurableWithinInterval);
    constexpr auto writeCount = 20;
    for (auto level = 0; level < writeCount; ++level)
        check(users.set("ann", {"Ann", level}));

    const auto waitForSync = periodicSyncInterval * 5;
    check(eacp::Threads::runEventLoopUntil([&] { return getSyncCount(users) > 0; },
                                           waitForSync));
    check(getSyncCount(users) < writeCount);
};

// --- Real processes ---------------------------------------------------------

auto tRealProcessesShareOneLog = test(
    "CollectionLog/writes from four real processes all land once while a reader "
    "process catches up line by line") = []
{
    constexpr auto writerCount = 4;
    const auto expectedDocumentCount =
        std::size_t {1 + writerCount * testing::logWriterSetCount};
    constexpr auto sumOfOneWritersValues =
        testing::logWriterSetCount * (testing::logWriterSetCount - 1) / 2;

    auto dir = TempDir {};
    auto shared =
        openLogDatabase(dir).collection<int>(testing::sharedLogCollectionName);
    check(shared.set("seed", 0));

    auto reader = testing::startLogReader(dir.path(), expectedDocumentCount);
    check(reader != nullptr);
    if (reader == nullptr)
        return;

    auto writers = std::vector<std::unique_ptr<eacp::Processes::Process>> {};
    for (auto index = 0; index < writerCount; ++index)
    {
        writers.push_back(testing::launchContender(
            "log-write", dir.path(), "writer" + std::to_string(index)));
    }
    for (auto& writer: writers)
        check(writer->wait() == 0);
    check(reader->wait() == 0);

    const auto expectedCount = std::to_string(expectedDocumentCount);
    const auto report = reader->output();
    check(report.find("documents=" + expectedCount + " ") != std::string::npos);
    check(report.find("valueSum="
                      + std::to_string(writerCount * sumOfOneWritersValues) + " ")
          != std::string::npos);
    check(report.find("fullReads=1 ") != std::string::npos);
    check(report.find("appliedLines=" + expectedCount + " ") != std::string::npos);
    check(report.find("corrupt=0") != std::string::npos);

    check(shared.size() == expectedDocumentCount);

    const auto text = readFileText(dir.logFile(testing::sharedLogCollectionName));
    const auto lines = splitIntoLines(text);
    check(endsWithNewline(text));
    check(lines.size() == 1 + 2 * expectedDocumentCount);

    const auto timesEachIdIsWritten = countTimesEachIdIsWritten(lines);
    check(timesEachIdIsWritten.size() == expectedDocumentCount);
    for (const auto& [id, times]: timesEachIdIsWritten)
        check(times == 1);
};

auto tCompactionReplacesALogAnotherProcessHoldsOpen = test(
    "CollectionLog/another process compacts the log while a reader process holds "
    "it open and this one keeps writing") = []
{
    constexpr auto documentCount = 50;
    constexpr auto compactionCount = 20;
    constexpr auto valueSum = documentCount * (documentCount - 1) / 2;

    auto dir = TempDir {};
    auto shared = openSharedLog(dir);
    for (auto index = 0; index < documentCount; ++index)
        check(shared.set("doc-" + std::to_string(index), index));
    const auto finalGeneration = shared.logActivity()->generation + compactionCount;

    auto reader = testing::startLogReaderHoldingItOpen(dir.path(), finalGeneration);
    check(reader != nullptr);
    if (reader == nullptr)
        return;

    const auto compactor = testing::launchContender(
        "log-compact", dir.path(), std::to_string(compactionCount));
    check(compactor->wait() == 0);
    check(compactor->output().find("compacted") != std::string::npos);
    check(reader->wait() == 0);

    const auto report = reader->output();
    check(report.find("documents=" + std::to_string(documentCount) + " ")
          != std::string::npos);
    check(report.find("valueSum=" + std::to_string(valueSum) + " ")
          != std::string::npos);
    check(report.find("generation=" + std::to_string(finalGeneration) + " ")
          != std::string::npos);
    check(report.find("corrupt=0") != std::string::npos);

    check(shared.size() == documentCount);
    check(shared.logActivity()->generation == finalGeneration);
    check(shared.set("after-compaction", documentCount));
    check(openSharedLog(dir).get("after-compaction") == documentCount);
};

auto tWritersAndACompactorShareOneLog =
    test("CollectionLog/writes from four real processes all land once while another "
         "process compacts the log over and over") = []
{
    constexpr auto writerCount = 4;
    const auto expectedDocumentCount =
        std::size_t {1 + writerCount * testing::pacedLogWriterSetCount};
    constexpr auto sumOfOneWritersValues =
        testing::pacedLogWriterSetCount * (testing::pacedLogWriterSetCount - 1) / 2;

    auto dir = TempDir {};
    auto shared = openSharedLog(dir);
    check(shared.set("seed", 0));

    auto compactor = testing::startLogCompactor(dir.path(), expectedDocumentCount);
    check(compactor != nullptr);
    if (compactor == nullptr)
        return;

    const auto getWriterMode = [](int index)
    {
        if (index % 2 == 0)
            return std::string {"log-write-paced"};
        return std::string {"log-write-paced-periodic-sync"};
    };
    auto writers = std::vector<std::unique_ptr<eacp::Processes::Process>> {};
    for (auto index = 0; index < writerCount; ++index)
    {
        writers.push_back(testing::launchContender(
            getWriterMode(index), dir.path(), "writer" + std::to_string(index)));
    }
    for (auto& writer: writers)
        check(writer->wait() == 0);
    check(compactor->wait() == 0);
    check(compactor->output().find("documents="
                                   + std::to_string(expectedDocumentCount))
          != std::string::npos);

    auto reopened = openSharedLog(dir);
    check(reopened.size() == expectedDocumentCount);
    check(!reopened.logActivity()->hasCorruptLine);
    auto valueSum = 0;
    for (const auto value: reopened.values())
        valueSum += value;
    check(valueSum == writerCount * sumOfOneWritersValues);

    const auto text = readFileText(dir.logFile(testing::sharedLogCollectionName));
    check(endsWithNewline(text));
    const auto timesEachIdIsWritten =
        countTimesEachIdIsWritten(splitIntoLines(text));
    check(timesEachIdIsWritten.size() == expectedDocumentCount);
    for (const auto& [id, times]: timesEachIdIsWritten)
        check(times == 1);
};
