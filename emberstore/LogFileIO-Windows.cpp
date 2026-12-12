#include "LogFileIO.h"

#include <eacp/Core/Utils/StdPath.h>

#ifndef WIN32_LEAN_AND_MEAN
    #define WIN32_LEAN_AND_MEAN
#endif
#include <windows.h>

#include <algorithm>
#include <atomic>
#include <cstddef>
#include <cstring>
#include <string>
#include <utility>
#include <vector>

namespace emberstore::detail
{
namespace
{
// Every handle lets other processes read, write, delete and rename the file,
// so a reader in one process never blocks a compaction's rename in another.
constexpr auto shareWithEveryone =
    DWORD {FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE};

// ReadFile and WriteFile take a 32-bit length, so larger spans go in pieces.
constexpr auto largestSingleTransfer = std::uint64_t {1} << 30;
constexpr auto fileIndexHighShiftBits = 32u;

HANDLE openHandle(const eacp::FilePath& path, DWORD access, DWORD disposition)
{
    const auto target = eacp::toStdPath(path);
    return ::CreateFileW(target.c_str(),
                         access,
                         shareWithEveryone,
                         nullptr,
                         disposition,
                         FILE_ATTRIBUTE_NORMAL,
                         nullptr);
}

OVERLAPPED makeOverlappedAt(std::uint64_t offset)
{
    auto position = ULARGE_INTEGER {};
    position.QuadPart = offset;
    auto overlapped = OVERLAPPED {};
    overlapped.Offset = position.LowPart;
    overlapped.OffsetHigh = position.HighPart;
    return overlapped;
}

std::uint64_t readFileIndexFromHandle(HANDLE handle)
{
    auto info = BY_HANDLE_FILE_INFORMATION {};
    if (!::GetFileInformationByHandle(handle, &info))
        return 0;
    const auto high = static_cast<std::uint64_t>(info.nFileIndexHigh);
    const auto low = static_cast<std::uint64_t>(info.nFileIndexLow);
    return (high << fileIndexHighShiftBits) | low;
}

// Writes with as many WriteFile calls as it takes; false when one fails.
bool writeEveryByte(HANDLE handle, std::string_view bytes)
{
    auto written = std::uint64_t {0};
    while (written < bytes.size())
    {
        const auto request =
            std::min<std::uint64_t>(bytes.size() - written, largestSingleTransfer);
        auto sent = DWORD {0};
        if (!::WriteFile(handle,
                         bytes.data() + written,
                         static_cast<DWORD>(request),
                         &sent,
                         nullptr)
            || sent == 0)
        {
            return false;
        }
        written += sent;
    }
    return true;
}

// A kept append handle still names the log when the file is linked and has the
// size the lock holder expects; a compaction's rename leaves the old file
// unlinked, and appending through it would lose the write.
bool isStillTheFileAtPath(HANDLE handle, std::uint64_t expectedFileSize)
{
    auto information = FILE_STANDARD_INFO {};
    if (!::GetFileInformationByHandleEx(
            handle, FileStandardInfo, &information, sizeof(information)))
    {
        return false;
    }
    if (information.DeletePending || information.NumberOfLinks == 0)
        return false;
    const auto size = static_cast<std::uint64_t>(information.EndOfFile.QuadPart);
    return size == expectedFileSize;
}

// MoveFileExW refuses to replace a file any process has open, whatever its
// sharing flags; the POSIX-semantics rename only needs FILE_SHARE_DELETE from
// them. Volumes without it (FAT, some network shares) refuse the call.
bool renameWithPosixSemantics(const eacp::FilePath& source,
                              const std::wstring& target)
{
    const auto handle = openHandle(source, DELETE | SYNCHRONIZE, OPEN_EXISTING);
    if (handle == INVALID_HANDLE_VALUE)
        return false;

    const auto nameByteCount = target.size() * sizeof(wchar_t);
    auto buffer = std::vector<std::byte>(sizeof(FILE_RENAME_INFO) + nameByteCount);
    auto* const information = reinterpret_cast<FILE_RENAME_INFO*>(buffer.data());
    information->Flags =
        FILE_RENAME_FLAG_REPLACE_IF_EXISTS | FILE_RENAME_FLAG_POSIX_SEMANTICS;
    information->RootDirectory = nullptr;
    information->FileNameLength = static_cast<DWORD>(nameByteCount);
    std::memcpy(information->FileName, target.data(), nameByteCount);

    const auto bufferByteCount = static_cast<DWORD>(buffer.size());
    const auto isRenamed =
        ::SetFileInformationByHandle(
            handle, FileRenameInfoEx, information, bufferByteCount)
        != 0;
    ::CloseHandle(handle);
    return isRenamed;
}
} // namespace

struct LogFileReader::Native
{
    HANDLE handle = INVALID_HANDLE_VALUE;
};

LogFileReader::LogFileReader(const eacp::FilePath& path)
    : native(std::make_unique<Native>())
{
    native->handle = openHandle(path, GENERIC_READ, OPEN_EXISTING);
}

LogFileReader::~LogFileReader()
{
    if (isOpen())
        ::CloseHandle(native->handle);
}

bool LogFileReader::isOpen() const { return native->handle != INVALID_HANDLE_VALUE; }

std::uint64_t LogFileReader::getSize() const
{
    auto size = LARGE_INTEGER {};
    if (!isOpen() || !::GetFileSizeEx(native->handle, &size))
        return 0;
    return static_cast<std::uint64_t>(size.QuadPart);
}

std::uint64_t LogFileReader::getFileIdentity() const
{
    if (!isOpen())
        return 0;
    return readFileIndexFromHandle(native->handle);
}

std::size_t LogFileReader::readInto(const ReadBufferRequest& request) const
{
    auto filled = std::size_t {0};
    const auto total = request.destination.size();
    while (isOpen() && filled < total)
    {
        const auto remaining = static_cast<std::uint64_t>(total - filled);
        const auto chunk = std::min<std::uint64_t>(remaining, largestSingleTransfer);
        auto overlapped = makeOverlappedAt(request.offset + filled);
        auto received = DWORD {0};
        if (!::ReadFile(native->handle,
                        request.destination.data() + filled,
                        static_cast<DWORD>(chunk),
                        &received,
                        &overlapped)
            || received == 0)
        {
            break;
        }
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
    HANDLE handle = INVALID_HANDLE_VALUE;
};

LogFileAppender::LogFileAppender(eacp::FilePath pathToUse)
    : path(std::move(pathToUse))
    , native(std::make_unique<Native>())
{
}

LogFileAppender::~LogFileAppender() { closeFile(); }

void LogFileAppender::closeFile()
{
    if (native->handle == INVALID_HANDLE_VALUE)
        return;
    ::CloseHandle(native->handle);
    native->handle = INVALID_HANDLE_VALUE;
}

bool LogFileAppender::appendBytes(std::string_view bytes,
                                  std::uint64_t expectedFileSize)
{
    if (native->handle != INVALID_HANDLE_VALUE
        && !isStillTheFileAtPath(native->handle, expectedFileSize))
    {
        closeFile();
    }
    if (native->handle == INVALID_HANDLE_VALUE)
        native->handle = openHandle(path, FILE_APPEND_DATA, OPEN_ALWAYS);
    if (native->handle == INVALID_HANDLE_VALUE)
        return false;

    const auto isComplete = writeEveryByte(native->handle, bytes);
    if (!isComplete)
        closeFile();
    return isComplete;
}

std::error_code replaceFile(const eacp::FilePath& source,
                            const eacp::FilePath& target)
{
    const auto targetPath = eacp::toStdPath(target);
    if (renameWithPosixSemantics(source, targetPath.wstring()))
        return {};

    const auto sourcePath = eacp::toStdPath(source);
    if (::MoveFileExW(
            sourcePath.c_str(), targetPath.c_str(), MOVEFILE_REPLACE_EXISTING))
    {
        return {};
    }
    const auto errorCode = static_cast<int>(::GetLastError());
    return std::error_code {errorCode, std::system_category()};
}

DiskSyncStatus syncFileToDiskWithStatus(const eacp::FilePath& path)
{
    const auto handle = openHandle(path, GENERIC_WRITE, OPEN_EXISTING);
    if (handle == INVALID_HANDLE_VALUE)
    {
        const auto error = ::GetLastError();
        if (error == ERROR_FILE_NOT_FOUND || error == ERROR_PATH_NOT_FOUND)
            return DiskSyncStatus::FileNotFound;
        return DiskSyncStatus::Failed;
    }
    const auto isSynced = ::FlushFileBuffers(handle) != 0;
    ::CloseHandle(handle);
    if (isSynced)
        return DiskSyncStatus::Synced;
    return DiskSyncStatus::Failed;
}

bool syncFileToDisk(const eacp::FilePath& path)
{
    return syncFileToDiskWithStatus(path) == DiskSyncStatus::Synced;
}

bool syncDirectoryToDisk(const eacp::FilePath&) { return true; }

std::uint64_t getFileIdentity(const eacp::FilePath& path)
{
    const auto handle = openHandle(path, FILE_READ_ATTRIBUTES, OPEN_EXISTING);
    if (handle == INVALID_HANDLE_VALUE)
        return 0;
    const auto identity = readFileIndexFromHandle(handle);
    ::CloseHandle(handle);
    return identity;
}

std::uint64_t getCurrentProcessId()
{
    return static_cast<std::uint64_t>(::GetCurrentProcessId());
}
} // namespace emberstore::detail
