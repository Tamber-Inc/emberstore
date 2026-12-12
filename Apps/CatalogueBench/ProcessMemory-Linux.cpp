#include "ProcessMemory.h"

#include <fstream>
#include <unistd.h>

namespace emberstore::catalogue_bench
{
namespace detail
{
struct StatmPageCounts
{
    std::uint64_t totalPages = 0;
    std::uint64_t residentPages = 0;
    std::uint64_t sharedPages = 0;
};

std::optional<StatmPageCounts> readStatmPageCounts()
{
    auto statmStream = std::ifstream {"/proc/self/statm"};
    auto counts = StatmPageCounts {};
    if (!(statmStream >> counts.totalPages >> counts.residentPages
          >> counts.sharedPages))
    {
        return std::nullopt;
    }
    return counts;
}

std::uint64_t calculatePrivateResidentPages(const StatmPageCounts& counts)
{
    if (counts.residentPages > counts.sharedPages)
        return counts.residentPages - counts.sharedPages;
    return 0;
}
} // namespace detail

std::optional<ProcessMemorySnapshot> captureCurrentProcessMemory()
{
    const auto pageSize = sysconf(_SC_PAGESIZE);
    if (pageSize <= 0)
        return std::nullopt;

    const auto counts = detail::readStatmPageCounts();
    if (!counts)
        return std::nullopt;

    const auto pageBytes = static_cast<std::uint64_t>(pageSize);
    const auto privatePages = detail::calculatePrivateResidentPages(*counts);
    return ProcessMemorySnapshot {
        counts->residentPages * pageBytes,
        privatePages * pageBytes,
    };
}
} // namespace emberstore::catalogue_bench
