#pragma once

#include <abc/brand_config.hpp>
#include <abc/launcher/manual_map.hpp>

#include <chrono>
#include <string>

ABC_NAMESPACE_BEGIN
namespace cli {

struct InjectorCliSpec final {
    std::string tool_name;
    std::wstring target_executable;
    std::wstring runtime_directory_name;
    std::wstring core_dll_name;
    launcher::ManualMapDelivery default_delivery{launcher::ManualMapDelivery::RemoteThread};
    std::chrono::seconds default_timeout{30};
};

[[nodiscard]] int RunInjectorCli(
    int argc, wchar_t** argv, const InjectorCliSpec& spec = {});

}  // namespace cli
ABC_NAMESPACE_END
