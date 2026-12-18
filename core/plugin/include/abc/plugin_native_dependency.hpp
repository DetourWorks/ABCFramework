#pragma once

#include <abc/brand_config.hpp>

#include <filesystem>
#include <string>
#include <string_view>
#include <vector>

ABC_NAMESPACE_BEGIN

enum class PluginNativeDependencyDiagnosticCode {
    InvalidPe,
    InvalidImportName,
    UnsupportedDelayImport,
    UnsupportedStaticTls,
    UnsupportedStaticCrt,
    PrivateCrtModule,
    PrivateSystemModule,
    CrtRuntimeUnavailable,
    MissingPrivateImport,
    ModuleNameConflict,
    InternalFailure,
};

struct PluginNativeDependencyDiagnostic {
    PluginNativeDependencyDiagnosticCode code{
        PluginNativeDependencyDiagnosticCode::InternalFailure};
    std::filesystem::path requester;
    std::wstring module_name;
    std::filesystem::path expected_path;
    std::filesystem::path loaded_path;
    std::string message;
};

struct PluginNativeDependencyPreflightResult {
    std::vector<PluginNativeDependencyDiagnostic> diagnostics;

    [[nodiscard]] bool Ok() const noexcept { return diagnostics.empty(); }
};

struct PluginNativeDependencyPreflightOptions {
    // Manual mapping cannot provide loader TLS or a private static CRT and
    // does not bind private imports through the process loader's name table.
    bool manual_mapping{};
    bool allow_host_sanitizer_runtime{};
};

[[nodiscard]] std::string_view PluginNativeDependencyDiagnosticCodeName(
    PluginNativeDependencyDiagnosticCode code) noexcept;

// Inspects the entry image plus package-private static and delay-load imports
// without mapping them. Private DLLs must live alongside the requesting DLL.
[[nodiscard]] PluginNativeDependencyPreflightResult PreflightPluginNativeDependencies(
    const std::filesystem::path& entry_file,
    PluginNativeDependencyPreflightOptions options = {}) noexcept;

ABC_NAMESPACE_END
