#include "abc/address_space_report.hpp"
#include <Windows.h>
#include <algorithm>
#include <sstream>

ABC_NAMESPACE_BEGIN
std::string BuildHookAddressSpaceReport(std::uintptr_t target) {
    SYSTEM_INFO system{};
    GetSystemInfo(&system);
    constexpr std::uintptr_t range = 0x80000000ull;
    const auto first = (std::max)(target > range ? target - range : 0,
        reinterpret_cast<std::uintptr_t>(system.lpMinimumApplicationAddress));
    const auto last = (std::min)(target > UINTPTR_MAX - range ? UINTPTR_MAX : target + range,
        reinterpret_cast<std::uintptr_t>(system.lpMaximumApplicationAddress));
    std::uint64_t regions{}, free{}, reserved{}, committed{}, granules{}, largest{};
    DWORD protection{};
    for (auto cursor = first; cursor < last;) {
        MEMORY_BASIC_INFORMATION info{};
        if (!VirtualQuery(reinterpret_cast<void*>(cursor), &info, sizeof(info))) break;
        const auto end = (std::min)(last, reinterpret_cast<std::uintptr_t>(info.BaseAddress) + info.RegionSize);
        if (end <= cursor) break;
        const auto size = end - cursor;
        ++regions;
        if (target >= cursor && target < end) protection = info.Protect;
        if (info.State == MEM_FREE) {
            free += size; largest = (std::max)(largest, size);
            const auto aligned = (cursor + 0xFFFF) & ~std::uintptr_t{0xFFFF};
            if (end > aligned) granules += (end - aligned) / 0x10000;
        } else if (info.State == MEM_RESERVE) reserved += size;
        else if (info.State == MEM_COMMIT) committed += size;
        cursor = end;
    }
    std::ostringstream out;
    out << "target=0x" << std::hex << target << " protection=0x" << protection << std::dec
        << " regions=" << regions << " free=" << free << " reserve=" << reserved
        << " commit=" << committed << " free64k=" << granules << " largest_free=" << largest;
    return out.str();
}
ABC_NAMESPACE_END
