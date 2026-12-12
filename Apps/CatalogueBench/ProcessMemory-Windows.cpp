#include "ProcessMemory.h"

#ifndef WIN32_LEAN_AND_MEAN
    #define WIN32_LEAN_AND_MEAN
#endif
#include <windows.h>
#include <psapi.h>

namespace emberstore::catalogue_bench
{
std::optional<ProcessMemorySnapshot> captureCurrentProcessMemory()
{
    auto counters = PROCESS_MEMORY_COUNTERS_EX {};
    counters.cb = sizeof(counters);
    const auto succeeded =
        ::GetProcessMemoryInfo(::GetCurrentProcess(),
                               reinterpret_cast<PPROCESS_MEMORY_COUNTERS>(&counters),
                               sizeof(counters));
    if (succeeded == 0)
        return std::nullopt;

    return ProcessMemorySnapshot {
        static_cast<std::uint64_t>(counters.WorkingSetSize),
        static_cast<std::uint64_t>(counters.PrivateUsage),
    };
}
} // namespace emberstore::catalogue_bench
