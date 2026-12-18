#pragma once

#include <abc/brand_config.hpp>

#include <abc/brand_abi_aliases.hpp>
#include <nlohmann/json_fwd.hpp>
#include <cstddef>
#include <cstdint>
#include <filesystem>
#include <memory>
#include <string>
#include <string_view>

ABC_NAMESPACE_BEGIN

inline constexpr std::size_t kMaximumPluginProfileBytes = 1024U * 1024U;

struct PluginProfileResult final {
    std::uint32_t code{abi::kSTATUS_V1_INVALID_ARGUMENT};
    std::string error;
    std::shared_ptr<nlohmann::json> document;
    [[nodiscard]] explicit operator bool() const noexcept { return document != nullptr; }
};

[[nodiscard]] PluginProfileResult ParsePluginProfile(std::string_view text);
[[nodiscard]] PluginProfileResult LoadPluginProfile(
    const std::filesystem::path& package_directory, std::string_view relative_path,
    std::string_view variant = {});

ABC_NAMESPACE_END
