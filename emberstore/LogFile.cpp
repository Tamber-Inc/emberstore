#include "LogFile.h"
#include "LogFileIO.h"

#include <Miro/Reflect.h>
#include <eacp/Core/Utils/StdPath.h>

#include <algorithm>
#include <chrono>
#include <condition_variable>
#include <cstdio>
#include <filesystem>
#include <fstream>
#include <mutex>
#include <system_error>
#include <thread>

namespace emberstore::detail
{
namespace
{
namespace fs = std::filesystem;

constexpr auto logFormatName = std::string_view {"emberstore-log"};
constexpr auto logFormatVersion = 1;

// A header line is about 60 bytes; a first line longer than this is not one.
constexpr auto longestHeaderLineByteCount = std::uint64_t {256};

constexpr auto lineEnd = '\n';
constexpr auto headerLineNumber = std::uint64_t {1};

struct LogHeader
{
    std::string format;
    int version = 0;
    std::int64_t generation = 0;

    MIRO_REFLECT(format, version, generation)
};

std::string makeHeaderLine(std::int64_t generation)
{
    const auto header =
        LogHeader {std::string {logFormatName}, logFormatVersion, generation};
    return Miro::toJSONString(header) + lineEnd;
}

std::optional<Miro::JSON> parseJson(std::string_view text)
{
    try
    {
        return Miro::Json::parse(text);
    }
    catch (const Miro::Json::Error&)
    {
        return std::nullopt;
    }
}

bool hasStringAt(const Miro::Json::Object& object, std::string_view key)
{
    const auto* const found = Miro::Json::find(object, key);
    return found != nullptr && found->isString();
}

bool hasIntegerAt(const Miro::Json::Object& object, std::string_view key)
{
    const auto* const found = Miro::Json::find(object, key);
    return found != nullptr && found->isInteger();
}

bool hasHeaderFields(const Miro::JSON& json)
{
    if (!json.isObject())
        return false;

    const auto& object = json.asObject();
    if (!hasStringAt(object, "format"))
        return false;
    if (!hasIntegerAt(object, "version"))
        return false;
    return hasIntegerAt(object, "generation");
}

std::optional<LogHeader> parseHeaderLine(std::string_view line)
{
    const auto json = parseJson(line);
    if (!json || !hasHeaderFields(*json))
        return std::nullopt;

    auto header = Miro::createFromJSON<LogHeader>(*json);
    if (header.format != logFormatName || header.version != logFormatVersion)
        return std::nullopt;
    return header;
}

// The log's first line as read: a header, the torn start of one, or a line
// that cannot be one, with the reason.
struct HeaderLine
{
    bool isTorn = false;
    std::string_view corruption;
    LogHeader header;
    std::uint64_t byteCountWithNewline = 0;
};

HeaderLine readHeaderLine(const LogFileReader& reader, std::uint64_t fileSize)
{
    const auto bytes =
        reader.readBytes(0, std::min(fileSize, longestHeaderLineByteCount));
    const auto headerEnd = bytes.find(lineEnd);
    auto line = HeaderLine {};
    if (headerEnd == std::string::npos)
    {
        if (fileSize >= longestHeaderLineByteCount)
            line.corruption = "the first line is too long to be a header";
        else
            line.isTorn = true;
        return line;
    }

    const auto header =
        parseHeaderLine(std::string_view {bytes}.substr(0, headerEnd));
    if (!header)
    {
        line.corruption =
            "the first line is not an emberstore-log header of a version this "
            "build reads";
        return line;
    }
    line.header = *header;
    line.byteCountWithNewline = headerEnd + 1;
    return line;
}

bool isWellFormedOperation(const Miro::JSON& operation)
{
    if (!operation.isObject())
        return false;

    const auto& object = operation.asObject();
    if (!hasStringAt(object, "op") || !hasStringAt(object, "id"))
        return false;

    const auto& kind = Miro::Json::find(object, "op")->asString();
    if (kind == "remove")
        return true;
    return kind == "set" && Miro::Json::find(object, "value") != nullptr;
}

bool createParentDirectory(const eacp::FilePath& path)
{
    const auto directory = eacp::toStdPath(path).parent_path();
    if (directory.empty())
        return true;

    auto error = std::error_code {};
    fs::create_directories(directory, error);
    if (error)
    {
        std::fprintf(stderr,
                     "emberstore: cannot create %s: %s\n",
                     directory.string().c_str(),
                     error.message().c_str());
        return false;
    }
    return true;
}

bool writeWholeFile(const fs::path& target, std::string_view bytes)
{
    auto output = std::ofstream {target, std::ios::binary | std::ios::trunc};
    output.write(bytes.data(), static_cast<std::streamsize>(bytes.size()));
    output.flush();
    return static_cast<bool>(output);
}
} // namespace

// Syncs the log on a thread of its own, at most once per periodicSyncInterval,
// so a DurableWithinInterval write never waits for the disk and the last write
// still reaches it when no write follows.
class LogFile::PeriodicSync
{
public:
    explicit PeriodicSync(LogFile& ownerToUse)
        : owner(ownerToUse)
        , worker([this] { runUntilStopped(); })
    {
    }

    ~PeriodicSync()
    {
        {
            const auto guard = std::lock_guard {mutex};
            isStopping = true;
        }
        wake.notify_one();
        worker.join();
    }

    PeriodicSync(const PeriodicSync&) = delete;
    PeriodicSync& operator=(const PeriodicSync&) = delete;

    void requestSync()
    {
        {
            const auto guard = std::lock_guard {mutex};
            isSyncRequested = true;
        }
        wake.notify_one();
    }

    void cancelRequest()
    {
        const auto guard = std::lock_guard {mutex};
        isSyncRequested = false;
    }

private:
    void runUntilStopped()
    {
        const auto interval = std::chrono::milliseconds {periodicSyncInterval.count};
        auto guard = std::unique_lock {mutex};
        for (;;)
        {
            wake.wait(guard, [this] { return isSyncRequested || isStopping; });
            if (isStopping)
                break;

            wake.wait_for(guard, interval, [this] { return isStopping; });
            if (isStopping)
                break;
            syncIfRequested(guard);
        }
        syncIfRequested(guard);
    }

    void syncIfRequested(std::unique_lock<std::mutex>& guard)
    {
        if (!isSyncRequested)
            return;
        isSyncRequested = false;
        guard.unlock();
        owner.syncNow();
        guard.lock();
    }

    LogFile& owner;
    std::mutex mutex;
    std::condition_variable wake;
    bool isSyncRequested = false;
    bool isStopping = false;
    std::thread worker;
};

LogFile::LogFile(eacp::FilePath pathToUse)
    : path(std::move(pathToUse))
    , appender(path)
{
}

LogFile::~LogFile() = default;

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

std::optional<UnappliedLines> LogFile::readUnappliedLines()
{
    const auto stamp = stampFile(path);
    if (hasReadOnce && stamp == stampAtLastRead)
        return std::nullopt;
    stampAtLastRead = stamp;
    const auto isFirstRead = !hasReadOnce;
    hasReadOnce = true;

    const auto reader = LogFileReader {path};
    if (!reader.isOpen())
        return forgetEverythingRead(isFirstRead);

    const auto size = reader.getSize();
    const auto headerLine = readHeaderLine(reader, size);
    if (headerLine.isTorn)
        return forgetEverythingRead(isFirstRead);
    if (!headerLine.corruption.empty())
    {
        reportCorruptLineNumber(headerLineNumber, headerLine.corruption);
        return std::nullopt;
    }

    const auto isFullRead =
        mustReadFromStart(isFirstRead, headerLine.header.generation, size);
    if (isFullRead)
        startFullRead(headerLine.header.generation, headerLine.byteCountWithNewline);
    else if (size == appliedByteCount)
        return std::nullopt;

    return UnappliedLines {
        isFullRead, reader.readBytes(appliedByteCount, size - appliedByteCount)};
}

bool LogFile::mustReadFromStart(bool isFirstRead,
                                std::int64_t generationInFile,
                                std::uint64_t fileSize) const
{
    if (isFirstRead || isCorrupt)
        return true;
    return generationInFile != generation || fileSize < appliedByteCount;
}

void LogFile::startFullRead(std::int64_t generationInFile,
                            std::uint64_t headerByteCount)
{
    generation = generationInFile;
    highestGenerationSeen = std::max(highestGenerationSeen, generation);
    appliedByteCount = headerByteCount;
    appliedLineNumber = headerLineNumber;
    isCorrupt = false;
    ++fullReadCount;
}

// The file is absent, or holds only the torn start of its header: nothing in
// it is committed.
std::optional<UnappliedLines> LogFile::forgetEverythingRead(bool isFirstRead)
{
    const auto hadNothing = !isFirstRead && appliedByteCount == 0;
    appliedByteCount = 0;
    appliedLineNumber = 0;
    generation = 0;
    isCorrupt = false;
    if (hadNothing)
        return std::nullopt;
    return UnappliedLines {true, {}};
}

void LogFile::markLineApplied(std::uint64_t byteCountWithNewline)
{
    appliedByteCount += byteCountWithNewline;
    ++appliedLineNumber;
    ++appliedLineCount;
}

void LogFile::reportCorruptLine(std::string_view reason)
{
    reportCorruptLineNumber(appliedLineNumber + 1, reason);
}

void LogFile::reportCorruptLineNumber(std::uint64_t lineNumber,
                                      std::string_view reason)
{
    isCorrupt = true;
    std::fprintf(stderr,
                 "emberstore: line %llu of %s is corrupt (%.*s). The lines after "
                 "it are not read, and writes are refused until it is repaired.\n",
                 static_cast<unsigned long long>(lineNumber),
                 path.str().c_str(),
                 static_cast<int>(reason.size()),
                 reason.data());
}

bool LogFile::prepareForAppend()
{
    if (isCorrupt)
    {
        std::fprintf(stderr,
                     "emberstore: not writing to %s, which has a corrupt line\n",
                     path.str().c_str());
        return false;
    }

    const auto stamp = stampFile(path);
    if (!stamp.exists || stamp.size <= appliedByteCount)
        return true;

    auto error = std::error_code {};
    fs::resize_file(eacp::toStdPath(path), appliedByteCount, error);
    if (error)
    {
        std::fprintf(stderr,
                     "emberstore: cannot cut the torn last line off %s: %s\n",
                     path.str().c_str(),
                     error.message().c_str());
        return false;
    }
    return true;
}

bool LogFile::appendLine(std::string_view line)
{
    auto bytes = std::string {};
    const auto isNewFile = appliedByteCount == 0;
    const auto newGeneration = highestGenerationSeen + 1;
    if (isNewFile)
    {
        if (!createParentDirectory(path))
            return false;
        bytes = makeHeaderLine(newGeneration);
    }
    const auto headerByteCount = bytes.size();
    bytes += line;

    if (!appender.appendBytes(bytes, appliedByteCount))
    {
        std::fprintf(
            stderr, "emberstore: failed appending to %s\n", path.str().c_str());
        return false;
    }

    if (isNewFile)
    {
        generation = newGeneration;
        highestGenerationSeen = newGeneration;
        appliedByteCount = headerByteCount;
        appliedLineNumber = headerLineNumber;
    }
    markLineApplied(line.size());
    stampAtLastRead = stampFile(path);
    hasReadOnce = true;
    return true;
}

bool LogFile::replaceWithCompactedFile(std::string_view documentsLine)
{
    const auto nextGeneration = std::max(generation, highestGenerationSeen) + 1;
    const auto bytes = makeHeaderLine(nextGeneration) + std::string {documentsLine};

    const auto target = eacp::toStdPath(path);
    const auto temp = fs::path {target}.concat(".tmp");
    const auto tempPath = eacp::FilePath {temp.string()};
    auto ignored = std::error_code {};

    if (!createParentDirectory(path))
        return false;

    if (!writeWholeFile(temp, bytes) || !syncFileToDisk(tempPath))
    {
        std::fprintf(
            stderr, "emberstore: failed writing %s\n", temp.string().c_str());
        fs::remove(temp, ignored);
        return false;
    }

    appender.closeFile();
    const auto error = replaceFile(tempPath, path);
    if (error)
    {
        std::fprintf(stderr,
                     "emberstore: cannot replace %s: %s\n",
                     target.string().c_str(),
                     error.message().c_str());
        fs::remove(temp, ignored);
        return false;
    }

    const auto directory = target.parent_path();
    if (!directory.empty())
        syncDirectoryToDisk(eacp::FilePath {directory.string()});
    ++syncCount;
    if (periodicSync)
        periodicSync->cancelRequest();

    generation = nextGeneration;
    highestGenerationSeen = nextGeneration;
    appliedByteCount = bytes.size();
    appliedLineNumber = headerLineNumber;
    if (!documentsLine.empty())
        ++appliedLineNumber;
    stampAtLastRead = stampFile(path);
    hasReadOnce = true;
    return true;
}

void LogFile::syncAfterWrite(Durability durability)
{
    if (durability == Durability::Durable)
    {
        syncNow();
        return;
    }

    if (durability == Durability::DurableWithinInterval)
    {
        if (!periodicSync)
            periodicSync = std::make_unique<PeriodicSync>(*this);
        periodicSync->requestSync();
    }
}

bool LogFile::flush()
{
    if (periodicSync)
        periodicSync->cancelRequest();
    return syncNow();
}

// Called from the message thread and from the periodic sync thread; it only
// reads the path, which never changes, and counts with an atomic.
bool LogFile::syncNow()
{
    if (!stampFile(path).exists)
        return true;

    if (!syncFileToDisk(path))
    {
        std::fprintf(stderr, "emberstore: failed syncing %s\n", path.str().c_str());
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

std::optional<Miro::JSON> parseBatchLine(std::string_view line)
{
    auto json = parseJson(line);
    if (!json || !json->isArray())
        return std::nullopt;

    const auto& operations = json->asArray();
    const auto isEveryOperationWellFormed =
        std::all_of(operations.begin(), operations.end(), isWellFormedOperation);
    if (!isEveryOperationWellFormed)
        return std::nullopt;
    return json;
}
} // namespace emberstore::detail
