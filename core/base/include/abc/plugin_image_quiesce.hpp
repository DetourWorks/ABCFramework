#pragma once

#include <abc/thread_quiesce.hpp>

ABC_NAMESPACE_BEGIN

// Invoke after callback sources close and generation leases drain.
inline bool QuiescePluginImageThreads(
    std::uintptr_t base, std::size_t size,
    std::chrono::steady_clock::time_point deadline) noexcept {
    return QuiesceExecutableRangeThreads(base, size, deadline, ThreadQuiesceStrategy::PluginImage);
}

ABC_NAMESPACE_END
