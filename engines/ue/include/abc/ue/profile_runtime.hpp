#pragma once

#include <abc/engine_compatibility.hpp>
#include <abc/hook_manager.hpp>
#include <abc/pattern_service.hpp>
#include <abc/ue/build_profile.hpp>
#include <abc/ue/engine_policy.hpp>
#include <abc/ue/reflection_query.hpp>
#include <abc/ue/symbol_resolver.hpp>
#include <abc/ue/traits.hpp>

#include <Windows.h>

#include <filesystem>
#include <functional>
#include <memory>
#include <mutex>
#include <optional>
#include <stop_token>
#include <string>
#include <string_view>
#include <vector>

ABC_NAMESPACE_BEGIN
namespace ue {

struct UeProfileRuntimeOptions final {
    std::string game_id;
    std::wstring default_module_name;
    std::filesystem::path runtime_root;
    std::filesystem::path profile_directory{L"profiles"};
    std::filesystem::path local_profile_directory{L"profiles-local"};
    std::filesystem::path managed_profile_directory{L"state/profiles/managed"};
    HMODULE game_module{};
    CoreMemoryServices memory_services;
    std::shared_ptr<HookManager> hooks;
    UeEnginePolicy engine_policy;
    UeGenerationTraits traits{kUe5Traits};
    std::vector<std::string> required_features;
    UeReflectionQueryOptions reflection_options{};
    std::function<void(FeatureLayoutValidatorRegistry&)> register_extra_validators;
};

struct UeProfileRuntimeSnapshot final {
    std::optional<BuildFingerprint> fingerprint;
    std::optional<BuildProfile> profile;
    ProfileResolutionSnapshot resolution;
    std::vector<ProfileDiagnostic> diagnostics;
};

class UeProfileRuntime final {
public:
    explicit UeProfileRuntime(UeProfileRuntimeOptions options);

    [[nodiscard]] bool Refresh(std::stop_token stop = {});
    [[nodiscard]] bool RevalidateDeferred();

    [[nodiscard]] UeProfileRuntimeSnapshot Snapshot() const;
    [[nodiscard]] EngineCompatibilitySnapshot CompatibilitySnapshot(
        std::vector<AvailableServiceVersion> services = {}) const;
    [[nodiscard]] std::string DiagnosticsJson() const;
    [[nodiscard]] std::string ExecuteReflectionQuery(std::string_view request) const;
    [[nodiscard]] std::shared_ptr<const SymbolMemory> Memory() const noexcept { return memory_; }
    [[nodiscard]] const UeProfileRuntimeOptions& Options() const noexcept { return options_; }
    [[nodiscard]] const std::vector<std::string>& RequiredFeatures() const noexcept {
        return required_features_;
    }

private:
    [[nodiscard]] std::filesystem::path ResolvePath(const std::filesystem::path& path) const;
    [[nodiscard]] FeatureLayoutValidatorRegistry Validators() const;

    UeProfileRuntimeOptions options_;
    std::vector<std::string> required_features_;
    std::shared_ptr<const SymbolMemory> memory_;
    mutable std::mutex mutex_;
    UeProfileRuntimeSnapshot snapshot_;
};

}  // namespace ue
ABC_NAMESPACE_END
