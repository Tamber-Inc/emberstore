#pragma once

#include <eacp/Core/Utils/FilePath.h>

#include <cstddef>
#include <cstdint>
#include <memory>
#include <span>
#include <string>
#include <string_view>
#include <system_error>

// The file operations an append-only log needs, one backend per platform.
namespace emberstore::detail
{
enum class DiskSyncStatus
{
    Synced,
    FileNotFound,
    Failed,
};

struct ReadBufferRequest
{
    std::uint64_t offset = 0;
    std::span<std::byte> destination;
};

// An open read handle on the log or its sidecar index. Reading through one
// handle keeps every read on the same underlying file even if a compaction
// renames a new file into place concurrently.
class LogFileReader
{
public:
    explicit LogFileReader(const eacp::FilePath& path);
    ~LogFileReader();

    LogFileReader(const LogFileReader&) = delete;
    LogFileReader& operator=(const LogFileReader&) = delete;

    bool isOpen() const;
    std::uint64_t getSize() const;
    std::uint64_t getFileIdentity() const;

    // Reads up to destination.size() bytes starting at offset without
    // allocating; returns the number of bytes actually read.
    std::size_t readInto(const ReadBufferRequest& request) const;

    // Up to byteCount bytes starting at offset; fewer at the end of the file.
    std::string readBytes(std::uint64_t offset, std::uint64_t byteCount) const;

private:
    struct Native;
    std::unique_ptr<Native> native;
};

// Adds bytes at the end of the log, and is used only under the inter-process
// lock. Windows keeps its handle between appends, because opening and closing
// the file there costs more than the write; POSIX opens the file each time.
class LogFileAppender
{
public:
    explicit LogFileAppender(eacp::FilePath pathToUse);
    ~LogFileAppender();

    LogFileAppender(const LogFileAppender&) = delete;
    LogFileAppender& operator=(const LogFileAppender&) = delete;

    // Creates the file if it is absent and adds bytes at its end, finishing a
    // partial write with more calls. expectedFileSize is the size of the file
    // at the path as known under the lock: a kept handle on a file of another
    // size, or on one no longer at the path, is reopened first.
    bool appendBytes(std::string_view bytes, std::uint64_t expectedFileSize);

    // Closes a kept handle, before this process replaces or truncates the file.
    void closeFile();

private:
    struct Native;

    eacp::FilePath path;
    std::unique_ptr<Native> native;
};

// Renames source over target, replacing it even while other processes have
// target open (Windows needs a POSIX-semantics rename for that).
std::error_code replaceFile(const eacp::FilePath& source,
                            const eacp::FilePath& target);

// Waits until the file's bytes are on the physical disk: F_FULLFSYNC on macOS,
// fdatasync on Linux, FlushFileBuffers on Windows.
DiskSyncStatus syncFileToDiskWithStatus(const eacp::FilePath& path);
bool syncFileToDisk(const eacp::FilePath& path);

// Waits until a rename inside the directory is on disk. Windows needs no
// separate step, so it returns true there.
bool syncDirectoryToDisk(const eacp::FilePath& directory);

// Returns the file's OS identity (inode on POSIX, file index on Windows), or 0
// when the file is absent or unreadable.
std::uint64_t getFileIdentity(const eacp::FilePath& path);

std::uint64_t getCurrentProcessId();
} // namespace emberstore::detail
