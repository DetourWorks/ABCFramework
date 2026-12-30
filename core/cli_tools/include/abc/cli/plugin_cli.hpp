#pragma once

#include <abc/brand_config.hpp>
#include <abc/plugin_manifest.hpp>

#include <functional>
#include <string>

ABC_NAMESPACE_BEGIN
namespace cli {

struct PluginCliSpec final {
    std::string tool_name;
    std::string bundle_extension;
    bool replace_existing_output{true};
    // Optional product-specific manifest validator (e.g. engine capability grant check).
    std::function<bool(const PluginManifest&)> validate_manifest;
};

[[nodiscard]] int RunPluginCli(
    int argc, wchar_t** argv, const PluginCliSpec& spec = {});

}  // namespace cli
ABC_NAMESPACE_END
