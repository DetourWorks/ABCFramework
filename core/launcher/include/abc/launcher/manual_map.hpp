#pragma once

#include <abc/brand_config.hpp>
#include <abc/launcher_config.hpp>
#include <Windows.h>

#include <chrono>
#include <cstdint>
#include <filesystem>
#include <stop_token>
#include <string>
#include <string_view>
#include <vector>

ABC_NAMESPACE_BEGIN
namespace launcher {

struct AttachableProcess final {
    DWORD process_id{};
    std::wstring executable_name;
    std::filesystem::path executable_path;
    bool owned_by_current_user{};
    bool x64{};
    DWORD inspection_error{};
    [[nodiscard]] bool Compatible() const noexcept {
        return process_id != 0 && owned_by_current_user && x64 && inspection_error == ERROR_SUCCESS;
    }
};

enum class ManualMapDelivery : std::uint8_t { RemoteThread, ThreadHijack, Automatic };
enum class ManualMapError : std::uint8_t {
    None, ProcessLaunchFailure, ProcessControlFailure, ProcessUnavailable, AccessDenied,
    DifferentUser, IncompatibleArchitecture, ImageUnavailable, ImageInvalid, AlreadyAttached,
    DependencyFailure, AllocationFailure, WriteFailure, ProtectionFailure, BootstrapFailure, Timeout,
};

inline constexpr std::uint32_t kLevelFromIni = 0xFFFFFFFFu;

struct ManualMapOptions final {
    DWORD process_id{};
    std::filesystem::path core_path;
    std::filesystem::path runtime_root;
    std::filesystem::path log_directory;
#if ABC_MANUAL_MAP_COMPATIBILITY
    // Retained source contract; the mapped runtime reads its own configuration.
    std::filesystem::path ini_path;
    std::uint32_t level{kLevelFromIni};
#endif
    std::chrono::milliseconds timeout{std::chrono::seconds(30)};
#if ABC_MANUAL_MAP_COMPATIBILITY
    bool compatibility_mode{false};
#else
    ManualMapDelivery delivery{ManualMapDelivery::RemoteThread};
#endif
};

struct ManualMapResult final {
    ManualMapError error{ManualMapError::None};
    DWORD win32_error{ERROR_SUCCESS};
    DWORD runtime_start_error{ERROR_SUCCESS};
    std::uintptr_t remote_image{};
    std::string message;
    [[nodiscard]] bool Ok() const noexcept { return error == ManualMapError::None; }
};

struct ManualMapLaunchOptions final {
    std::filesystem::path launcher_path;
    std::wstring launcher_arguments;
    std::filesystem::path working_directory;
#if !ABC_MANUAL_MAP_COMPATIBILITY
    std::filesystem::path hook_path;
#endif
    std::wstring target_executable_name{ABC_LAUNCHER_GAME_EXECUTABLE_W};
    DWORD creation_flags{};
    std::chrono::milliseconds target_timeout{std::chrono::minutes(2)};
    std::chrono::milliseconds loader_timeout{std::chrono::minutes(2)};
    ManualMapOptions manual_map;
};

struct ManualMapLaunchResult final {
    ManualMapResult mapping;
    DWORD process_id{};
    [[nodiscard]] bool Ok() const noexcept { return process_id != 0 && mapping.Ok(); }
};

[[nodiscard]] AttachableProcess InspectAttachableProcess(DWORD process_id) noexcept;
[[nodiscard]] std::vector<AttachableProcess> EnumerateAttachableProcesses(
    std::wstring_view executable_name = ABC_LAUNCHER_GAME_EXECUTABLE_W) noexcept;
// Cancellation ends discovery/loader waits; an in-progress remote bootstrap finishes reporting.
[[nodiscard]] ManualMapLaunchResult LaunchAndManualMapRuntimeCore(
    const ManualMapLaunchOptions& options, std::stop_token stop = {}) noexcept;
#if ABC_MANUAL_MAP_COMPATIBILITY
std::filesystem::path ResolveOverlayIniPath(const std::filesystem::path& explicit_path,
    const std::filesystem::path& log_directory);
[[nodiscard]] ManualMapResult ManualMapRuntimeCore(const ManualMapOptions& options) noexcept;
#else
[[nodiscard]] ManualMapResult AttachToRunningProcess(const ManualMapOptions& options) noexcept;
#endif

}
ABC_NAMESPACE_END
