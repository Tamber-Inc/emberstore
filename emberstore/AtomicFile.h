#pragma once

#include <eacp/Core/Utils/FilePath.h>

#include <cstdint>
#include <optional>
#include <string>
#include <string_view>

namespace emberstore
{
// How hard a write tries to survive a power loss.
//
//   Atomic — write a sibling temp file and rename() it over the target. The
//     rename is atomic, so a reader (or a crash) ever sees the whole old file
//     or the whole new one, never a half-written or truncated one. This alone
//     is what stops "crashed mid-save" from wiping a user's data.
//
//   Durable — Atomic, plus fsync the data before the rename and fsync the
//     directory after it, so the bytes and the rename itself outlive an OS
//     crash or power cut. Costs a few milliseconds per write.
//
//   DurableWithinInterval — for an append-only log collection, a background
//     thread syncs the log at most once per interval (see CollectionLog.h), so
//     a power cut loses at most the writes of the last interval. A whole-file
//     write has no background thread to sync it later, so it syncs as Durable.
//
// An append-only log collection reads them as: Atomic never syncs, Durable
// syncs before the write returns, DurableWithinInterval syncs in the background.
enum class Durability
{
    Atomic,
    Durable,
    DurableWithinInterval,
};

// nullopt when the file is absent or unreadable (an empty file reads as "").
std::optional<std::string> readTextFile(const eacp::FilePath& path);

// Writes bytes to path via a temp sibling + rename (see Durability). Creates
// parent directories. Returns false and logs on any IO failure — the target
// file is left untouched, never partially overwritten.
bool writeFileAtomically(const eacp::FilePath& path,
                         std::string_view bytes,
                         Durability durability);

namespace detail
{
// Identity for a file's contents — existence, last-write time, byte size, and
// OS file identity (inode on POSIX, file index on Windows). Two absent files
// compare equal. Including fileId ensures an atomic rename within the same
// timestamp tick and byte size is still detected as a replacement.
struct FileStamp
{
    bool exists = false;
    std::int64_t modifiedTicks = 0;
    std::uintmax_t size = 0;
    std::uint64_t fileId = 0;

    bool operator==(const FileStamp& other) const = default;
};

FileStamp stampFile(const eacp::FilePath& path);
} // namespace detail
} // namespace emberstore
