#include "LogFileIO.h"
#include "DiskSync-Posix.h"

#include <eacp/Core/Utils/StdPath.h>

#include <fcntl.h>
#include <sys/stat.h>
#include <unistd.h>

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

bool syncPathToDisk(const eacp::FilePath& path)
{
    const auto descriptor = openDescriptor(path, O_RDONLY | O_CLOEXEC);
    if (descriptor < 0)
        return false;
    const auto isSynced = syncDescriptorToDisk(descriptor);
    ::close(descriptor);
    return isSynced;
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

std::string LogFileReader::readBytes(std::uint64_t offset,
                                     std::uint64_t byteCount) const
{
    auto bytes = std::string(byteCount, '\0');
    auto filled = std::uint64_t {0};
    while (isOpen() && filled < byteCount)
    {
        const auto position = static_cast<off_t>(offset + filled);
        const auto received = ::pread(
            native->descriptor, bytes.data() + filled, byteCount - filled, position);
        if (received < 0 && errno == EINTR)
            continue;
        if (received <= 0)
            break;
        filled += static_cast<std::uint64_t>(received);
    }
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

bool syncFileToDisk(const eacp::FilePath& path) { return syncPathToDisk(path); }

bool syncDirectoryToDisk(const eacp::FilePath& directory)
{
    return syncPathToDisk(directory);
}
} // namespace emberstore::detail
