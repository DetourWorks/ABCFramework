#pragma once

#include <abc/brand_config.hpp>
#include <filesystem>
#include <optional>
#include <string>

ABC_NAMESPACE_BEGIN
namespace detail {

// Read one complete, size-bounded file while allowing atomic replacement.
[[nodiscard]] std::optional<std::string> ReadPluginManifestFile(const std::filesystem::path& path);

}  // namespace detail
ABC_NAMESPACE_END
