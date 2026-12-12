#pragma once

#include <cstdint>
#include <optional>

namespace emberstore::catalogue_bench
{
struct ProcessMemorySnapshot
{
    std::uint64_t residentBytes = 0;
    std::uint64_t footprintOrPrivateBytes = 0;
};

std::optional<ProcessMemorySnapshot> captureCurrentProcessMemory();
} // namespace emberstore::catalogue_bench
