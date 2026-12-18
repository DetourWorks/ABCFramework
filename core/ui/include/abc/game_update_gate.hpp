#pragma once
#include <abc/brand_config.hpp>
#include <mutex>
#include <utility>

ABC_NAMESPACE_BEGIN
// Game ingress must keep pumping while Lifecycle/Worker owns the plugin gate.
// A stop cleanup queued to Game cannot wait behind that same gate.
template<class F> bool TryGameUpdate(std::mutex& gate, F&& update) {
    std::unique_lock lock(gate, std::try_to_lock);
    if (!lock.owns_lock()) return false;
    std::forward<F>(update)();
    return true;
}
ABC_NAMESPACE_END
