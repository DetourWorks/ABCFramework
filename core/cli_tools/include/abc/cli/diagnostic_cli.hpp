#pragma once

#include <abc/brand_config.hpp>

#include <Windows.h>

#include <functional>
#include <string>

ABC_NAMESPACE_BEGIN
namespace cli {

struct DiagnosticCliSpec final {
    std::string tool_name;
    std::string brand_name;
    std::wstring pipe_prefix;
    std::string game_executable;
    bool include_ue_commands{true};
    bool include_pak_commands{false};
    std::string extra_commands_help;
    std::string usage_override;
    // Return empty and set win32_error to abort with exit code 3 (e.g. ERROR_ACCESS_DENIED).
    std::function<std::wstring(DWORD pid, DWORD& win32_error)> resolve_pipe_name;
};

[[nodiscard]] int RunDiagnosticCli(
    int argc, wchar_t** argv, const DiagnosticCliSpec& spec = {});

}  // namespace cli
ABC_NAMESPACE_END
