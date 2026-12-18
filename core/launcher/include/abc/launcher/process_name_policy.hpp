#pragma once

#include <abc/brand_config.hpp>

#include <cwctype>
#include <span>
#include <string_view>

ABC_NAMESPACE_BEGIN
namespace launcher_policy {
namespace detail {

inline bool LauncherNameStartsWith(std::wstring_view name, std::wstring_view prefix) noexcept {
    if (name.size() < prefix.size()) {
        return false;
    }
    for (std::size_t index = 0; index < prefix.size(); ++index) {
        if (std::towlower(name[index]) != std::towlower(prefix[index])) {
            return false;
        }
    }
    return true;
}

} // namespace detail

inline bool MatchesLauncherProcessName(
    std::wstring_view name, std::span<const std::wstring_view> exact_names,
    std::span<const std::wstring_view> prefixes) noexcept {
    for (const auto exact : exact_names) {
        if (name.size() == exact.size() && detail::LauncherNameStartsWith(name, exact)) {
            return true;
        }
    }
    for (const auto prefix : prefixes) {
        if (!prefix.empty() && detail::LauncherNameStartsWith(name, prefix)) {
            return true;
        }
    }
    return false;
}

} // namespace launcher_policy
ABC_NAMESPACE_END
