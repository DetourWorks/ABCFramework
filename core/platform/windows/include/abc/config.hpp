#pragma once

#include <abc/i18n.hpp>
#include <abc/brand_config.hpp>

#include <cstddef>
#include <filesystem>
#include <string>
#include <vector>

ABC_NAMESPACE_BEGIN

struct ConfigDiagnostic final {
    std::string key;
    std::string message;
};

struct SymbolConfig {
    std::string name;
    std::wstring module;
    std::string section;
    std::string pattern;
    std::size_t rip_offset{};
    std::size_t instruction_size{};
    std::ptrdiff_t addend{};
};

struct AnalyzerConfig {
    AnalyzerConfig();
    std::wstring pipe_prefix;
    std::size_t max_scan_results{1024};
    std::vector<SymbolConfig> symbols;

    bool platform_enabled{true};
    bool platform_visible{};
    bool platform_embedded{true};
    bool platform_attach_to_process_window{true};
    unsigned platform_toggle_key{0x2d};
    unsigned platform_hide_all_key{0x2e};
    LanguagePreference platform_language{LanguagePreference::Auto};
    std::filesystem::path plugin_directory{L"plugins"};
    bool telemetry_enabled{true};
    std::wstring telemetry_endpoint;
    double update_slow_milliseconds{2.0};
    double draw_slow_milliseconds{4.0};
    std::size_t player_snapshot_tick_interval{1};
    std::size_t entity_snapshot_tick_interval{1};
    std::size_t actor_snapshot_tick_interval{60};
    bool entity_direct_position{true};
    std::string game_id;
    std::filesystem::path profile_directory{L"profiles"};
    std::filesystem::path local_profile_directory{L"profiles-local"};
    std::filesystem::path managed_profile_directory{L"state/profiles/managed"};
    std::vector<ConfigDiagnostic> diagnostics;
    static AnalyzerConfig Load(const std::filesystem::path& path);
};

ABC_NAMESPACE_END
