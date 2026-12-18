#pragma once
#include <abc/brand_config.hpp>
#include <array>
#include <cstddef>
#include <cstdint>

ABC_NAMESPACE_BEGIN
class Unhooker final {
public:
    static constexpr std::size_t kHotPatchPrefix = 5;
    static constexpr std::size_t kMaximumEntryBytes = 32;
    explicit Unhooker(std::uintptr_t target) noexcept;
    bool Valid() const noexcept { return size_ >= prefix_ + 5; }
    void TrimAfterHook() noexcept;
    void ReadOverlay(std::uintptr_t address, void* out, std::size_t size) const noexcept;
    bool ForceRestore() noexcept;
    std::uintptr_t PatchedAddress() const noexcept { return target_ + patch_begin_; }
    std::size_t PatchedSize() const noexcept { return patched_; }
private:
    std::uintptr_t target_{};
    // MinHook can use the five hot-patch bytes immediately before a short entry.
    std::array<std::uint8_t, kHotPatchPrefix + kMaximumEntryBytes> saved_{};
    std::size_t size_{};
    std::size_t prefix_{};
    std::size_t patch_begin_{};
    std::size_t patched_{};
};
ABC_NAMESPACE_END
