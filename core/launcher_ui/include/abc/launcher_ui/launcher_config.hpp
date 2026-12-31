#pragma once

#include <abc/brand_config.hpp>
#include <abc/platform_ui_theme.hpp>

#include <Windows.h>

#include <array>
#include <filesystem>
#include <map>
#include <string>
#include <string_view>

ABC_NAMESPACE_BEGIN
namespace launcher_ui {

inline constexpr std::array<int, 4> kLauncherFrameRates{30, 60, 120, 144};
inline constexpr int kLauncherDefaultFrameRate = 60;

[[nodiscard]] int LauncherFrameRatePreset(double value) noexcept;

struct LauncherClientPaths final {
    std::filesystem::path game_directory;
    std::filesystem::path launcher_executable;
    // Session-only approval flag for clients whose cached launcher path must be confirmed by the user.
    bool launcher_executable_approved{};
};

struct LauncherThemeArtwork final {
    std::string background;
    int background_mode{-1};
    float surface_opacity{-1.0f};
};

struct LauncherUpdateConfig final {
    bool auto_check{true};
    std::string endpoint;
    std::string skipped_version;
};

struct LauncherConfig final {
    std::string selected_client{"default"};
    std::map<std::string, LauncherClientPaths, std::less<>> clients;
    bool skip_official_launcher{true};
    bool close_after_attach{false};
    bool compatibility_mode{false};
    std::string theme{"paper"};
    std::string language{"auto"};
    LauncherThemeArtwork artwork;
    PlatformUiCustomColors custom_colors;
    int frame_rate_limit{kLauncherDefaultFrameRate};
    LauncherUpdateConfig update;

    [[nodiscard]] LauncherClientPaths& ForClient(std::string_view key) {
        auto it = clients.find(key);
        if (it == clients.end()) {
            it = clients.emplace(std::string(key), LauncherClientPaths{}).first;
        }
        return it->second;
    }

    [[nodiscard]] const LauncherClientPaths* FindClient(std::string_view key) const noexcept {
        const auto it = clients.find(key);
        return it == clients.end() ? nullptr : &it->second;
    }
};

struct LauncherConfigLoadResult final {
    LauncherConfig config;
    bool loaded{};
    DWORD win32_error{ERROR_SUCCESS};
    std::string message;
};

struct LauncherConfigSaveResult final {
    DWORD win32_error{ERROR_SUCCESS};
    std::string message;

    [[nodiscard]] bool Ok() const noexcept { return win32_error == ERROR_SUCCESS; }
};

[[nodiscard]] std::filesystem::path DefaultLauncherConfigPath(
    const std::filesystem::path& payload_root) noexcept;
[[nodiscard]] LauncherConfigLoadResult LoadLauncherConfig(
    const std::filesystem::path& path, std::string_view default_theme = "paper") noexcept;
[[nodiscard]] LauncherConfigSaveResult SaveLauncherConfig(
    const std::filesystem::path& path, const LauncherConfig& config) noexcept;

}  // namespace launcher_ui
ABC_NAMESPACE_END
