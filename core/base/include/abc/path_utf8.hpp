#pragma once
#include <abc/brand_config.hpp>

#include <filesystem>
#include <string>

ABC_NAMESPACE_BEGIN

// UI strings and JSON use UTF-8 even when Windows uses a different ANSI code page.
[[nodiscard]] inline std::string PathToUtf8(const std::filesystem::path& path) {
    const auto utf8 = path.u8string();
    return {utf8.begin(), utf8.end()};
}

[[nodiscard]] inline std::string GenericPathToUtf8(const std::filesystem::path& path) {
    const auto utf8 = path.generic_u8string();
    return {utf8.begin(), utf8.end()};
}

ABC_NAMESPACE_END
