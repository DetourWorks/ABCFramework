#pragma once

#include <abc/brand_config.hpp>

#include <string>

ABC_NAMESPACE_BEGIN
namespace cli {

struct InspectCliSpec final {
    std::string tool_name;
};

[[nodiscard]] int RunInspectCli(
    int argc, wchar_t** argv, const InspectCliSpec& spec = {});

}  // namespace cli
ABC_NAMESPACE_END
