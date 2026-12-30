#pragma once

#include <abc/brand_config.hpp>
#include <abc/launcher_ui/launcher_config.hpp>
#include <abc/i18n.hpp>

#include <Windows.h>

#include <cstdint>
#include <filesystem>
#include <functional>
#include <span>
#include <string>
#include <vector>

ABC_NAMESPACE_BEGIN
namespace launcher_ui {

struct LauncherClientSpec final {
    // Persisted key inside <Brand>Launcher.json ("default", "cn", "global", ...).
    std::string key{"default"};
    // Display label shown in the client switcher when more than one client is declared.
    std::string label{"Default"};
    // Executable name monitored for running processes (e.g. "AC2-Win64-Shipping.exe").
    std::wstring game_executable;
    // Executable path relative to game_directory (defaults to game_executable).
    std::filesystem::path relative_game_executable;
    // Optional official launcher executable name (e.g. "launcher.exe").
    std::wstring launcher_executable;
    // Optional command-line arguments passed when launching the game directly.
    std::wstring direct_launch_arguments;
    // Optional product-specific installation discovery (Steam VDF, registry, etc.).
    std::function<LauncherClientPaths(const LauncherClientPaths& preferred)> discover_paths;
};

struct LauncherCustomTabSpec final {
    std::string id;
    std::string label;
    // Draws inside the standard frosted glass body card.
    std::function<void(HWND window, const Translator& translator, float dpi_scale, bool busy)> draw;
};

struct LauncherAppSpec final {
    std::wstring window_title;
    // Embedded PNG bytes for the title-bar logo (falls back to RT_RCDATA resource 101).
    std::span<const std::uint8_t> logo_png;
    int logo_resource_id{101};
    int icon_resource_id{201};

    // Runtime subfolder under the launcher directory (defaults to L"<Brand>").
    std::wstring runtime_directory_name;
    // Relative path to the runtime INI file inside runtime_root (defaults to config/<brand>.ini).
    std::filesystem::path ini_relative_path;

    // Optional links rendered in Settings -> About.
    std::string repository_url;
    std::string discord_url;

    // Default theme palette when no launcher configuration exists yet ("paper", "naiwa", ...).
    std::string default_theme{"paper"};

    // Elevate to administrator on startup if the target game requires it.
    bool require_administrator{false};

    // UI feature toggles on the Launch page.
    bool show_official_launcher_path{false};
    bool show_inject_running_button{true};
    bool show_skip_official_launcher_toggle{false};
    bool show_close_after_attach_toggle{true};
    bool show_compatibility_mode_toggle{false};
    bool enable_release_updates{true};

    // Launch delivery: when true and official launcher is skipped, start the game executable
    // directly, wait for target_executable to initialize, and manual-map Core into it.
    bool direct_launch_wait_and_attach{true};

    // At least one client spec describing the target game executable.
    std::vector<LauncherClientSpec> clients;

    // Optional product-specific tabs inserted between Launch and Settings (e.g. Mods).
    std::vector<LauncherCustomTabSpec> extra_tabs;
};

// Runs the complete Liquid Glass desktop launcher message loop until exit.
[[nodiscard]] int RunLauncherApp(
    HINSTANCE instance, PWSTR command_line, LauncherAppSpec spec);

}  // namespace launcher_ui
ABC_NAMESPACE_END
