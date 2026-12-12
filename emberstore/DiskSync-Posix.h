#pragma once

// Implemented once per POSIX platform, because macOS needs F_FULLFSYNC where
// Linux's fdatasync is enough.
namespace emberstore::detail
{
bool syncDescriptorToDisk(int descriptor);
} // namespace emberstore::detail
