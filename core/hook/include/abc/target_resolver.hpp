#pragma once
#include <abc/brand_config.hpp>
#include <cstddef>
#include <cstdint>
#include <functional>
#include <string_view>

ABC_NAMESPACE_BEGIN
bool ReadHookMemory(std::uintptr_t address, void* out, std::size_t size) noexcept;
bool IsHookExecutable(std::uintptr_t address) noexcept;
std::uintptr_t FollowJmp(std::uintptr_t address, bool follow,
    const std::function<bool(std::uintptr_t)>& stop = {}) noexcept;
std::uintptr_t ResolveImportSlot(std::uintptr_t module, std::string_view imported_module,
    std::string_view symbol, std::uint32_t ordinal) noexcept;
ABC_NAMESPACE_END
