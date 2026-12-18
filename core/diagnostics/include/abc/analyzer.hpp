#pragma once

#include <abc/config.hpp>
#include <abc/pattern_service.hpp>

#include <cstdint>
#include <filesystem>
#include <functional>
#include <string>
#include <string_view>
#include <vector>

ABC_NAMESPACE_BEGIN

class Analyzer;

struct AnalyzerCommand final {
    std::string name;
    std::function<std::string(const Analyzer&, std::string_view)> execute;
};

// Engine commands are supplied by the product composition root. The shared analyzer
// owns only process-memory diagnostics, command transport, and generic snapshots.
struct AnalyzerOptions final {
    using StatusProvider = std::function<std::string()>;
    StatusProvider runtime_status;
    CoreMemoryServices memory_services;
    StatusProvider profile_status;
    std::string snapshot_key{"symbols"};
    std::string profile_unavailable_error;
    std::string profile_failure_error{"profile diagnostics failed"};
    std::vector<std::string> help_commands;
    std::vector<AnalyzerCommand> commands;
};

class Analyzer final {
public:
    Analyzer(std::filesystem::path root, AnalyzerConfig config, AnalyzerOptions options = {});

    [[nodiscard]] std::string Execute(std::string_view command) const;
    [[nodiscard]] std::string BuildSnapshot() const;
    [[nodiscard]] const std::filesystem::path& Root() const noexcept { return root_; }
    [[nodiscard]] const CoreMemoryServices& MemoryServices() const noexcept {
        return memory_services_;
    }
    [[nodiscard]] std::string ProfileSnapshot() const;
    [[nodiscard]] std::string PluginSnapshot() const;
    [[nodiscard]] std::string HeapScan(
        std::string_view encoding, std::string_view needle, std::size_t limit) const;
    [[nodiscard]] std::string HeapScan(std::string_view arguments) const;

private:
    std::string ModulesJson() const;
    std::string SectionsJson(std::wstring_view module_name) const;
    std::string RegionsJson(std::wstring_view module_name) const;
    std::string ScanJson(
        std::wstring_view module_name, std::string_view section,
        std::string_view pattern_text) const;
    std::string XrefsJson(std::wstring_view module_name, std::uintptr_t target) const;
    std::string SymbolsJson() const;

    std::filesystem::path root_;
    AnalyzerConfig config_;
    AnalyzerOptions options_;
    CoreMemoryServices memory_services_;
};

ABC_NAMESPACE_END
