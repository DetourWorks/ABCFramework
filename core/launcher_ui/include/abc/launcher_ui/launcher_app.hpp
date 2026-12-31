#pragma once

#include <abc/brand_config.hpp>
#include <abc/launcher_ui/launcher_config.hpp>
#include <abc/i18n.hpp>

#include <Windows.h>
#include <d3d11.h>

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
    // Require explicit in-session user selection/approval before invoking official launcher.
    bool require_launcher_approval{false};
    // Optional product-specific installation discovery (Steam VDF, registry, etc.).
    std::function<LauncherClientPaths(const LauncherClientPaths& preferred)> discover_paths;
};

struct LauncherTabContext final {
    HWND window{};
    ID3D11Device* device{};
    ID3D11DeviceContext* context{};
    const Translator* translator{};
    float dpi_scale{1.0f};
    bool busy{};
    std::string selected_client;
    std::filesystem::path game_directory;
    std::filesystem::path launcher_executable;
    std::filesystem::path runtime_root;
    std::filesystem::path payload_root;
    std::function<void()> request_redraw;
};

struct LauncherExternalLink final {
    std::string label;
    std::string url;
};

struct LauncherLaunchModeSpec final {
    std::string id;
    std::string label;
    std::function<void(const LauncherTabContext& context)> draw;
};

struct LauncherCustomTabSpec final {
    std::string id;
    std::string label;
    // Legacy simple draw callback inside the standard frosted glass body card.
    std::function<void(HWND window, const Translator& translator, float dpi_scale, bool busy)> draw;
    // Rich draw callback with D3D11 device/context, client state, and redraw hook.
    std::function<void(const LauncherTabContext& context)> draw_with_context;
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
    bool default_close_after_attach{false};
    bool default_skip_official_launcher{true};
    int default_frame_rate{0};
    std::vector<int> frame_rate_presets;

    // Elevate to administrator on startup if the target game requires it.
    bool require_administrator{false};

    // UI feature toggles on the Launch page.
    bool show_official_launcher_path{false};
    bool show_inject_running_button{true};
    bool show_open_official_launcher_button{false};
    bool show_skip_official_launcher_toggle{false};
    bool show_close_after_attach_toggle{true};
    bool show_compatibility_mode_toggle{false};
    bool enable_release_updates{true};
    bool enable_telemetry{true};
    bool accept_dropped_files{false};

    // Optional extra icon codepoints baked into the launcher font atlas alongside the defaults.
    std::vector<char32_t> extra_icons;

    // Optional label overrides for optional launch-page controls.
    std::string primary_launch_mode_label;
    std::string skip_official_launcher_label;
    std::string compatibility_mode_label;
    std::string open_official_launcher_label;
    std::vector<LauncherLaunchModeSpec> extra_launch_modes;

    // Optional footer widget drawn on the left side of the Launch command row.
    std::function<void(const LauncherTabContext& context)> draw_launch_footer_left;

    // Optional section drawn inside Settings right above About (e.g. product support links).
    std::function<void(const LauncherTabContext& context)> draw_settings_footer;

    // Optional product-specific release mirror / extra download link extractor.
    std::function<std::vector<LauncherExternalLink>(
        const std::string& release_json, const Translator& translator)> extract_update_links;

    // Optional product-specific config persistence adapters (preserves legacy JSON schemas).
    std::function<LauncherConfigLoadResult(const std::filesystem::path& payload_root)> load_config;
    std::function<LauncherConfigSaveResult(
        const std::filesystem::path& payload_root, const LauncherConfig& config)> save_config;

    // Optional window message filter invoked before default Win32 handling (e.g. WM_DROPFILES).
    std::function<bool(HWND window, UINT message, WPARAM wparam, LPARAM lparam)> on_window_message;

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
