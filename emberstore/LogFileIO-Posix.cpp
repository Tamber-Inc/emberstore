#include "LogFileIO.h"
#include "DiskSync-Posix.h"

#include <eacp/Core/Utils/StdPath.h>

#include <fcntl.h>
#include <sys/stat.h>
#include <unistd.h>

#include <atomic>
#include <cerrno>
#include <filesystem>
#include <utility>

namespace emberstore::detail
{
namespace
{
// Read and write for the owner, read for everyone else, as a plain file gets.
constexpr auto newFilePermissions = mode_t {0644};

int openDescriptor(const eacp::FilePath& path, int flags)
{
    const auto target = eacp::toStdPath(path);
    for (;;)
    {
        const auto descriptor = ::open(target.c_str(), flags, newFilePermissions);
        if (descriptor >= 0 || errno != EINTR)
            return descriptor;
    }
}

DiskSyncStatus syncPathToDiskWithStatus(const eacp::FilePath& path)
{
    const auto descriptor = openDescriptor(path, O_RDONLY | O_CLOEXEC);
    if (descriptor < 0)
    {
        if (errno == ENOENT)
            return DiskSyncStatus::FileNotFound;
        return DiskSyncStatus::Failed;
    }
    const auto isSynced = syncDescriptorToDisk(descriptor);
    ::close(descriptor);
    if (isSynced)
        return DiskSyncStatus::Synced;
    return DiskSyncStatus::Failed;
}
} // namespace

struct LogFileReader::Native
{
    int descriptor = -1;
};

LogFileReader::LogFileReader(const eacp::FilePath& path)
    : native(std::make_unique<Native>())
{
    native->descriptor = openDescriptor(path, O_RDONLY | O_CLOEXEC);
}

LogFileReader::~LogFileReader()
{
    if (native->descriptor >= 0)
        ::close(native->descriptor);
}

bool LogFileReader::isOpen() const { return native->descriptor >= 0; }

std::uint64_t LogFileReader::getSize() const
{
    struct stat status {};
    if (!isOpen() || ::fstat(native->descriptor, &status) != 0)
        return 0;
    return static_cast<std::uint64_t>(status.st_size);
}

std::uint64_t LogFileReader::getFileIdentity() const
{
    struct stat status {};
    if (!isOpen() || ::fstat(native->descriptor, &status) != 0)
        return 0;
    return static_cast<std::uint64_t>(status.st_ino);
}

std::size_t LogFileReader::readInto(const ReadBufferRequest& request) const
{
    auto filled = std::size_t {0};
    const auto total = request.destination.size();
    while (isOpen() && filled < total)
    {
        const auto position = static_cast<off_t>(request.offset + filled);
        const auto received = ::pread(native->descriptor,
                                      request.destination.data() + filled,
                                      total - filled,
                                      position);
        if (received < 0 && errno == EINTR)
            continue;
        if (received <= 0)
            break;
        filled += static_cast<std::size_t>(received);
    }
    return filled;
}

std::string LogFileReader::readBytes(std::uint64_t offset,
                                     std::uint64_t byteCount) const
{
    auto bytes = std::string(static_cast<std::size_t>(byteCount), '\0');
    const auto writable = std::as_writable_bytes(std::span {bytes});
    const auto filled = readInto({offset, writable});
    bytes.resize(filled);
    return bytes;
}

struct LogFileAppender::Native
{
};

LogFileAppender::LogFileAppender(eacp::FilePath pathToUse)
    : path(std::move(pathToUse))
    , native(std::make_unique<Native>())
{
}

LogFileAppender::~LogFileAppender() = default;

void LogFileAppender::closeFile() {}

bool LogFileAppender::appendBytes(std::string_view bytes, std::uint64_t)
{
    const auto descriptor =
        openDescriptor(path, O_WRONLY | O_APPEND | O_CREAT | O_CLOEXEC);
    if (descriptor < 0)
        return false;

    auto written = std::size_t {0};
    while (written < bytes.size())
    {
        const auto sent =
            ::write(descriptor, bytes.data() + written, bytes.size() - written);
        if (sent < 0 && errno == EINTR)
            continue;
        if (sent <= 0)
            break;
        written += static_cast<std::size_t>(sent);
    }
    ::close(descriptor);
    return written == bytes.size();
}

std::error_code replaceFile(const eacp::FilePath& source,
                            const eacp::FilePath& target)
{
    auto error = std::error_code {};
    std::filesystem::rename(eacp::toStdPath(source), eacp::toStdPath(target), error);
    return error;
}

DiskSyncStatus syncFileToDiskWithStatus(const eacp::FilePath& path)
{
    return syncPathToDiskWithStatus(path);
}

bool syncFileToDisk(const eacp::FilePath& path)
{
    return syncPathToDiskWithStatus(path) == DiskSyncStatus::Synced;
}

bool syncDirectoryToDisk(const eacp::FilePath& directory)
{
    return syncPathToDiskWithStatus(directory) == DiskSyncStatus::Synced;
}

std::uint64_t getFileIdentity(const eacp::FilePath& path)
{
    const auto target = eacp::toStdPath(path);
    struct stat status {};
    if (::stat(target.c_str(), &status) != 0)
        return 0;
    return static_cast<std::uint64_t>(status.st_ino);
}

std::uint64_t getCurrentProcessId()
{
    return static_cast<std::uint64_t>(::getpid());
}
} // namespace emberstore::detail
