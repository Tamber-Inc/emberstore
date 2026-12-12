#include "AtomicFile.h"
#include "LogFileIO.h"

#include <eacp/Core/Utils/StdPath.h>

#include <cstdio>
#include <filesystem>
#include <fstream>
#include <iterator>
#include <system_error>

namespace emberstore
{
namespace
{
namespace fs = std::filesystem;

bool createDirectoryIfPresent(const eacp::FilePath& directory)
{
    if (directory.empty())
        return true;

    auto error = std::error_code {};
    fs::create_directories(eacp::toStdPath(directory), error);
    if (!error)
        return true;

    std::fprintf(stderr,
                 "emberstore: cannot create %s: %s\n",
                 directory.str().c_str(),
                 error.message().c_str());
    return false;
}

bool writeTempSibling(const eacp::FilePath& tempPath, std::string_view bytes)
{
    const auto temp = eacp::toStdPath(tempPath);
    auto output = std::ofstream {temp, std::ios::binary | std::ios::trunc};
    output.write(bytes.data(), static_cast<std::streamsize>(bytes.size()));
    output.flush();
    if (output)
        return true;

    std::fprintf(stderr, "emberstore: failed writing %s\n", tempPath.str().c_str());
    auto ignored = std::error_code {};
    fs::remove(temp, ignored);
    return false;
}
} // namespace

std::optional<std::string> readTextFile(const eacp::FilePath& path)
{
    // An fstream over a std::filesystem::path handles Unicode paths on Windows;
    // a UTF-8 fopen would be mangled by the ANSI code page there.
    auto input = std::ifstream {eacp::toStdPath(path), std::ios::binary};
    if (!input.is_open())
        return std::nullopt;

    return std::string {std::istreambuf_iterator<char> {input},
                        std::istreambuf_iterator<char> {}};
}

bool writeFileAtomically(const eacp::FilePath& path,
                         std::string_view bytes,
                         Durability durability)
{
    const auto directory = path.parentDirectory();
    if (!createDirectoryIfPresent(directory))
        return false;

    const auto tempPath = eacp::FilePath {path.str() + ".tmp"};
    if (!writeTempSibling(tempPath, bytes))
        return false;

    if (durability != Durability::Atomic)
        detail::syncFileToDisk(tempPath);

    const auto error = detail::replaceFile(tempPath, path);
    if (error)
    {
        std::fprintf(stderr,
                     "emberstore: cannot replace %s: %s\n",
                     path.str().c_str(),
                     error.message().c_str());
        auto ignored = std::error_code {};
        fs::remove(eacp::toStdPath(tempPath), ignored);
        return false;
    }

    if (durability != Durability::Atomic && !directory.empty())
        detail::syncDirectoryToDisk(directory);

    return true;
}

namespace detail
{
FileStamp stampFile(const eacp::FilePath& path)
{
    const auto target = eacp::toStdPath(path);
    auto error = std::error_code {};

    auto stamp = FileStamp {};
    const auto modified = fs::last_write_time(target, error);
    if (error)
        return {};

    stamp.size = fs::file_size(target, error);
    if (error)
        return {};

    stamp.modifiedTicks =
        static_cast<std::int64_t>(modified.time_since_epoch().count());
    stamp.fileId = getFileIdentity(path);
    stamp.exists = true;
    return stamp;
}
} // namespace detail
} // namespace emberstore
