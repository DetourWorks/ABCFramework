#include <abc/brand_config.hpp>
#pragma once

#include <abc/brand_abi_aliases.hpp>

#include <filesystem>

ABC_NAMESPACE_BEGIN

struct BootstrapRuntimeResult {
    DWORD error{ERROR_SUCCESS};
    HMODULE module{};

    [[nodiscard]] explicit operator bool() const noexcept {
        return error == ERROR_SUCCESS && module != nullptr;
    }
};

// Loads Core into the current process and invokes its versioned bootstrap
// entry. The caller owns the returned module reference after a successful start.
[[nodiscard]] BootstrapRuntimeResult StartRuntimeCore(
    const std::filesystem::path& core_path,
    const abi::StartInfo& start_info) noexcept;

ABC_NAMESPACE_END
