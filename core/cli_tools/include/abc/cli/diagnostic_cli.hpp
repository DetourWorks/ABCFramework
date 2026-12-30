#pragma once

#include <abc/brand_config.hpp>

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
};

[[nodiscard]] int RunDiagnosticCli(
    int argc, wchar_t** argv, const DiagnosticCliSpec& spec = {});

}  // namespace cli
ABC_NAMESPACE_END
