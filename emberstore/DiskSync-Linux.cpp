#include "DiskSync-Posix.h"

#include <unistd.h>

namespace emberstore::detail
{
bool syncDescriptorToDisk(int descriptor) { return ::fdatasync(descriptor) == 0; }
} // namespace emberstore::detail
