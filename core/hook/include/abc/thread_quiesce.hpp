#pragma once
#include <abc/brand_config.hpp>
#include <chrono>
#include <cstddef>
#include <cstdint>
ABC_NAMESPACE_BEGIN
enum class ThreadQuiesceStrategy : std::uint8_t {
    MinHookTrampoline,
    FarInlineTrampoline,
    PluginImage
};

// Call after every ingress to the range has been redirected. Both strategies
// inspect RIP; trampolines inspect at most two metadata-backed return frames
// plus bounded transparent NTDLL syscall returns,
// while plugin images follow at most 32 reliably unwindable return frames.
// Incomplete unrelated stacks do not prevent reclamation. Thread contexts are
// copied for inspection and never modified in the target thread.
bool QuiesceExecutableRangeThreads(std::uintptr_t base,std::size_t size,
    std::chrono::steady_clock::time_point deadline,
    ThreadQuiesceStrategy strategy = ThreadQuiesceStrategy::PluginImage) noexcept;
ABC_NAMESPACE_END
