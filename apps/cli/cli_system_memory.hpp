#pragma once

#include <cstdint>
#include <optional>

// What the operating system says about memory. A figure that cannot be read is left unknown, never guessed here.
namespace roadscript::cli {
    enum class MemoryPressure { Unknown, Normal, Warning, Critical };

    struct SystemMemory {
        std::optional<std::uint64_t> installedBytes; // physical memory in the computer
        MemoryPressure pressure = MemoryPressure::Unknown; // the system's own judgement of how short of memory it is
    };

    SystemMemory querySystemMemory();

    // The memory this process holds now, as Activity Monitor counts it; 0 when it cannot be read.
    std::uint64_t currentMemoryFootprint();
} // namespace roadscript::cli
