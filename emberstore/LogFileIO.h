#pragma once

#include <eacp/Core/Utils/FilePath.h>

#include <cstdint>
#include <memory>
#include <string>
#include <string_view>
#include <system_error>

// The file operations an append-only log needs, one backend per platform.
namespace emberstore::detail
{
// An open read handle on the log. Reading the first line and the new lines
// through one handle means both come from the same file, even if a compaction
// renames a new file into place between the two reads.
class LogFileReader
{
public:
    explicit LogFileReader(const eacp::FilePath& path);
    ~LogFileReader();

    LogFileReader(const LogFileReader&) = delete;
    LogFileReader& operator=(const LogFileReader&) = delete;

    bool isOpen() const;
    std::uint64_t getSize() const;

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

    // Closes a kept handle, before this process replaces the file itself.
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
bool syncFileToDisk(const eacp::FilePath& path);

// Waits until a rename inside the directory is on disk. Windows needs no
// separate step, so it returns true there.
bool syncDirectoryToDisk(const eacp::FilePath& directory);
} // namespace emberstore::detail
