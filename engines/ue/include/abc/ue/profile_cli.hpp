#pragma once

#include <abc/brand_config.hpp>

#include <string>

ABC_NAMESPACE_BEGIN
namespace ue {

struct UeProfileCliSpec final {
    std::string tool_name;
    std::string default_game;
};

[[nodiscard]] int RunUeProfileCli(
    int argc, wchar_t** argv, const UeProfileCliSpec& spec = {});

}  // namespace ue
ABC_NAMESPACE_END
