#include "cli_system_memory.hpp"

#if defined(__APPLE__)
#include <mach/mach.h>
#include <sys/sysctl.h>
#endif

namespace roadscript::cli {
    SystemMemory querySystemMemory() {
        SystemMemory memory;
#if defined(__APPLE__)
        std::uint64_t installed = 0;
        std::size_t size = sizeof installed;
        if (sysctlbyname("hw.memsize", &installed, &size, nullptr, 0) == 0 && size == sizeof installed &&
            installed != 0) {
            memory.installedBytes = installed;
        }
        // The level behind the system's memory-pressure notifications: 1 normal, 2 warning, 4 critical. Free pages are
        // not asked for: macOS keeps few of them by design, so they do not say how much memory could be had.
        int level = 0;
        size = sizeof level;
        if (sysctlbyname("kern.memorystatus_vm_pressure_level", &level, &size, nullptr, 0) == 0 && size == sizeof level) {
            if (level == 1) {
                memory.pressure = MemoryPressure::Normal;
            } else if (level == 2) {
                memory.pressure = MemoryPressure::Warning;
            } else if (level == 4) {
                memory.pressure = MemoryPressure::Critical;
            }
        }
#endif
        return memory;
    }

    std::uint64_t currentMemoryFootprint() {
#if defined(__APPLE__)
        task_vm_info_data_t info{};
        mach_msg_type_number_t count = TASK_VM_INFO_COUNT;
        if (task_info(mach_task_self(), TASK_VM_INFO, reinterpret_cast<task_info_t>(&info), &count) == KERN_SUCCESS) {
            return info.phys_footprint;
        }
#endif
        return 0;
    }
} // namespace roadscript::cli
