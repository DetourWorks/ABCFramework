#pragma once
#include <abc/hook_manager.hpp>
#include <abc/brand_abi_aliases.hpp>
#include <filesystem>
#include <memory>
#include <string>

ABC_NAMESPACE_BEGIN
namespace unity {
struct UnityMethodHookPlan {
    void* identity{};
    void* original{};
    std::uint32_t flags{};
    HookManager::StrategyFactory strategy;
};
// Lifecycle prepares immutable compatibility evidence; Game does no Profile I/O.
void LoadUnityMethodHookProfile(const std::filesystem::path& source) noexcept;
abi::StatusV1 PrepareUnityMethodHook(const abi::UnityMethodHookRequestV1& request,
                                    HookManager& hooks, UnityMethodHookPlan& plan, std::string& error) noexcept;
abi::StatusV1 RefreshUnityMethodHookDomain() noexcept;
}
ABC_NAMESPACE_END
