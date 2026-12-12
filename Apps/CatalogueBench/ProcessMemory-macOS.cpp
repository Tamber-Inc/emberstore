#include "ProcessMemory.h"

#include <mach/mach.h>

namespace emberstore::catalogue_bench
{
std::optional<ProcessMemorySnapshot> captureCurrentProcessMemory()
{
    auto vmInfo = task_vm_info_data_t {};
    auto count = mach_msg_type_number_t {TASK_VM_INFO_COUNT};
    const auto status = task_info(mach_task_self(),
                                  TASK_VM_INFO,
                                  reinterpret_cast<task_info_t>(&vmInfo),
                                  &count);
    if (status != KERN_SUCCESS)
        return std::nullopt;

    return ProcessMemorySnapshot {
        static_cast<std::uint64_t>(vmInfo.resident_size),
        static_cast<std::uint64_t>(vmInfo.phys_footprint),
    };
}
} // namespace emberstore::catalogue_bench
