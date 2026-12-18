#include "abc/unhooker.hpp"
#include "abc/target_resolver.hpp"
#include <Windows.h>
#include <algorithm>
#include <cstring>

ABC_NAMESPACE_BEGIN
Unhooker::Unhooker(std::uintptr_t target) noexcept : target_(target) {
    MEMORY_BASIC_INFORMATION info{};
    if (!VirtualQuery(reinterpret_cast<void*>(target), &info, sizeof(info))) return;
    const auto available = (std::min)(kMaximumEntryBytes, reinterpret_cast<std::uintptr_t>(info.BaseAddress) + info.RegionSize - target);
    if (target >= kHotPatchPrefix && ReadHookMemory(target - kHotPatchPrefix, saved_.data(), kHotPatchPrefix)) {
        prefix_ = kHotPatchPrefix;
        target_ -= prefix_;
    }
    size_ = prefix_ + available;
    if (!ReadHookMemory(target, saved_.data() + prefix_, available)) size_ = 0;
}
void Unhooker::TrimAfterHook() noexcept {
    decltype(saved_) current{};
    if (!ReadHookMemory(target_, current.data(), size_)) return;
    patch_begin_ = 0;
    while (patch_begin_ < size_ && current[patch_begin_] == saved_[patch_begin_]) ++patch_begin_;
    if (patch_begin_ == size_) { patched_ = 0; return; }
    auto end = size_;
    while (end > patch_begin_ && current[end - 1] == saved_[end - 1]) --end;
    patched_ = (std::min)(size_ - patch_begin_, (std::max)(std::size_t{5},end - patch_begin_));
}
void Unhooker::ReadOverlay(std::uintptr_t address, void* out, std::size_t size) const noexcept {
    const auto begin = (std::max)(address, target_ + patch_begin_);
    const auto end = (std::min)(address + size, target_ + patch_begin_ + patched_);
    if (end > begin) std::memcpy(static_cast<std::uint8_t*>(out) + begin - address,
        saved_.data() + begin - target_, end - begin);
}
bool Unhooker::ForceRestore() noexcept {
    if (!patched_) return true;
    auto* target = reinterpret_cast<void*>(target_ + patch_begin_);
    DWORD previous{};
    if (!VirtualProtect(target, patched_, PAGE_EXECUTE_READWRITE, &previous)) return false;
    std::memcpy(target, saved_.data() + patch_begin_, patched_);
    DWORD ignored{};
    const bool restored = VirtualProtect(target, patched_, previous, &ignored) != FALSE;
    return FlushInstructionCache(GetCurrentProcess(), target, patched_) && restored;
}
ABC_NAMESPACE_END
