#include "DiskSync-Posix.h"

#include <fcntl.h>
#include <unistd.h>

namespace emberstore::detail
{
// fsync on macOS only hands the bytes to the drive, whose cache can still lose
// them in a power cut; F_FULLFSYNC waits for the drive. Filesystems that do not
// support it (some network and FAT volumes) refuse it, and get fsync instead.
bool syncDescriptorToDisk(int descriptor)
{
    if (::fcntl(descriptor, F_FULLFSYNC) != -1)
        return true;
    return ::fsync(descriptor) == 0;
}
} // namespace emberstore::detail
