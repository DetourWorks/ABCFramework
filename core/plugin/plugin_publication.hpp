#pragma once

#include <abc/brand_config.hpp>
#include <filesystem>

ABC_NAMESPACE_BEGIN
namespace detail {
// An exclusive publisher can release a package without changing its timestamps.
[[nodiscard]] bool PluginPublicationBusy(const std::filesystem::path& package);
}  // namespace detail
ABC_NAMESPACE_END
