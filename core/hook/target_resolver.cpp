#include "abc/target_resolver.hpp"
#include <Windows.h>
extern "C" {
#include <hde64.h>
}
#include <algorithm>
#include <array>
#include <cstring>
#include <limits>

ABC_NAMESPACE_BEGIN
namespace {
bool GuardedCopy(void* destination, const void* source, std::size_t size) noexcept {
    __try {
        std::memcpy(destination, source, size);
        return true;
    } __except (GetExceptionCode() == EXCEPTION_ACCESS_VIOLATION ||
                GetExceptionCode() == EXCEPTION_IN_PAGE_ERROR
                    ? EXCEPTION_EXECUTE_HANDLER
                    : EXCEPTION_CONTINUE_SEARCH) {
        return false;
    }
}
// Every covering region must be committed, guard-free and readable; this never changes page
// protection, it only reports whether the range can be read and the copy itself is SEH-guarded.
bool RangeReadable(std::uintptr_t address, std::size_t size) noexcept {
    const auto end = address + size;
    auto cursor = address;
    while (cursor < end) {
        MEMORY_BASIC_INFORMATION info{};
        if (!VirtualQuery(reinterpret_cast<void*>(cursor), &info, sizeof(info)) ||
            info.State != MEM_COMMIT || (info.Protect & PAGE_GUARD)) return false;
        const auto base = info.Protect & 0xffu;
        const bool readable = base == PAGE_READONLY || base == PAGE_READWRITE ||
            base == PAGE_WRITECOPY || base == PAGE_EXECUTE_READ ||
            base == PAGE_EXECUTE_READWRITE || base == PAGE_EXECUTE_WRITECOPY;
        if (!readable) return false;
        const auto region_end = reinterpret_cast<std::uintptr_t>(info.BaseAddress) + info.RegionSize;
        if (region_end <= cursor) return false;
        cursor = (std::min)(region_end, end);
    }
    return true;
}
}  // namespace

bool ReadHookMemory(std::uintptr_t address, void* out, std::size_t size) noexcept {
    if (size == 0) return true;
    if (address == 0 || out == nullptr ||
        size > (std::numeric_limits<std::uintptr_t>::max)() - address) return false;
    return RangeReadable(address, size) &&
        GuardedCopy(out, reinterpret_cast<const void*>(address), size);
}

bool IsHookExecutable(std::uintptr_t address) noexcept {
    MEMORY_BASIC_INFORMATION info{};
    if (!VirtualQuery(reinterpret_cast<void*>(address), &info, sizeof(info)) ||
        info.State != MEM_COMMIT || (info.Protect & (PAGE_GUARD | PAGE_NOACCESS))) return false;
    return (info.Protect & (PAGE_EXECUTE | PAGE_EXECUTE_READ | PAGE_EXECUTE_READWRITE | PAGE_EXECUTE_WRITECOPY)) != 0;
}

namespace {
HMODULE ModuleOf(std::uintptr_t address) noexcept {
    HMODULE module{};
    GetModuleHandleExW(GET_MODULE_HANDLE_EX_FLAG_FROM_ADDRESS | GET_MODULE_HANDLE_EX_FLAG_UNCHANGED_REFCOUNT,
        reinterpret_cast<LPCWSTR>(address), &module);
    return module;
}
bool ImageHeaders(std::uintptr_t base, IMAGE_NT_HEADERS64& nt) noexcept {
    IMAGE_DOS_HEADER dos{};
    return ReadHookMemory(base, &dos, sizeof(dos)) && dos.e_magic == IMAGE_DOS_SIGNATURE &&
        dos.e_lfanew > 0 && dos.e_lfanew <= 0x100000 &&
        ReadHookMemory(base + dos.e_lfanew, &nt, sizeof(nt)) && nt.Signature == IMAGE_NT_SIGNATURE &&
        nt.OptionalHeader.Magic == IMAGE_NT_OPTIONAL_HDR64_MAGIC;
}
bool Contains(std::uint32_t image_size, std::uint64_t rva, std::size_t size) noexcept {
    return rva < image_size && size <= image_size - rva;
}
bool ImageStringEquals(std::uintptr_t base, std::uint32_t image_size,
                       std::uint64_t rva, std::string_view expected, bool ignore_case) noexcept {
    if (!Contains(image_size, rva, expected.size() + 1)) return false;
    for (std::size_t i = 0; i <= expected.size(); ++i) {
        char ch{};
        if (!ReadHookMemory(base + rva + i, &ch, 1)) return false;
        char want = i == expected.size() ? '\0' : expected[i];
        if (ignore_case) {
            if (ch >= 'A' && ch <= 'Z') ch += 'a' - 'A';
            if (want >= 'A' && want <= 'Z') want += 'a' - 'A';
        }
        if (ch != want) return false;
    }
    return true;
}
}

std::uintptr_t FollowJmp(std::uintptr_t address, bool follow,
    const std::function<bool(std::uintptr_t)>& stop) noexcept {
    if (!follow) return address;
    std::array<std::uintptr_t, 16> visited{};
    HMODULE origin = ModuleOf(address);
    for (std::size_t hop = 0; hop < visited.size(); ++hop) {
        if ((stop && stop(address)) || !IsHookExecutable(address)) break;
        if (std::find(visited.begin(), visited.begin() + hop, address) != visited.begin() + hop) break;
        visited[hop] = address;
        std::array<std::uint8_t, 16> bytes{};
        MEMORY_BASIC_INFORMATION info{};
        if (!VirtualQuery(reinterpret_cast<void*>(address), &info, sizeof(info))) break;
        const auto available = reinterpret_cast<std::uintptr_t>(info.BaseAddress) + info.RegionSize - address;
        const auto count = (std::min)(available, std::size_t{15});
        if (!ReadHookMemory(address, bytes.data(), count)) break;
        hde64s instruction{};
        const auto length = hde64_disasm(bytes.data(), &instruction);
        if ((instruction.flags & F_ERROR) || length > count) break;
        std::uintptr_t next{}, slot{};
        if (bytes[0] == 0xEB && length == 2) next = address + 2 + static_cast<std::int8_t>(bytes[1]);
        else if (bytes[0] == 0xE9 && length == 5) {
            std::int32_t displacement{};
            std::memcpy(&displacement, bytes.data() + 1, 4);
            next = address + 5 + displacement;
        } else if ((bytes[0] == 0xFF && bytes[1] == 0x25 && length == 6) ||
                   (bytes[0] == 0x48 && bytes[1] == 0xFF && bytes[2] == 0x25 && length == 7)) {
            std::int32_t displacement{};
            const auto prefix = bytes[0] == 0x48 ? 1u : 0u;
            std::memcpy(&displacement, bytes.data() + prefix + 2, 4);
            slot = address + length + displacement;
            if (!ReadHookMemory(slot, &next, sizeof(next))) break;
        } else break;
        if (!IsHookExecutable(next)) break;
        if (!origin) break; // Private trampolines are never trusted as module thunks.
        if (slot) {
            IMAGE_NT_HEADERS64 nt{};
            const auto base = reinterpret_cast<std::uintptr_t>(origin);
            if (!ImageHeaders(base, nt) || slot < base ||
                !Contains(nt.OptionalHeader.SizeOfImage, slot - base, sizeof(void*))) break;
            origin = ModuleOf(next);
        } else if (ModuleOf(next) != origin) break;
        if (std::find(visited.begin(), visited.begin() + hop + 1, next) != visited.begin() + hop + 1) break;
        address = next;
    }
    return address;
}

std::uintptr_t ResolveImportSlot(std::uintptr_t base, std::string_view imported_module,
    std::string_view symbol, std::uint32_t ordinal) noexcept {
    IMAGE_NT_HEADERS64 nt{};
    if (!ImageHeaders(base, nt) || (symbol.empty() && (!ordinal || ordinal > 65535))) return 0;
    const auto size = nt.OptionalHeader.SizeOfImage;
    if (nt.OptionalHeader.NumberOfRvaAndSizes <= IMAGE_DIRECTORY_ENTRY_IMPORT) return 0;
    const auto directory = nt.OptionalHeader.DataDirectory[IMAGE_DIRECTORY_ENTRY_IMPORT];
    if (!directory.VirtualAddress || !Contains(size, directory.VirtualAddress, directory.Size)) return 0;
    for (std::size_t offset = 0; offset + sizeof(IMAGE_IMPORT_DESCRIPTOR) <= directory.Size;
         offset += sizeof(IMAGE_IMPORT_DESCRIPTOR)) {
        IMAGE_IMPORT_DESCRIPTOR descriptor{};
        if (!ReadHookMemory(base + directory.VirtualAddress + offset, &descriptor, sizeof(descriptor))) return 0;
        if (!descriptor.Name) break;
        if (!ImageStringEquals(base, size, descriptor.Name, imported_module, true)) continue;
        // A loaded image with no lookup table has lost its symbol/ordinal names.
        if (!descriptor.OriginalFirstThunk || !descriptor.FirstThunk) continue;
        for (std::uint64_t i = 0;; ++i) {
            const auto lookup = std::uint64_t{descriptor.OriginalFirstThunk} + i * 8;
            const auto slot = std::uint64_t{descriptor.FirstThunk} + i * 8;
            std::uint64_t entry{};
            if (!Contains(size, lookup, 8) || !Contains(size, slot, 8) ||
                !ReadHookMemory(base + lookup, &entry, 8) || !entry) break;
            if (IMAGE_SNAP_BY_ORDINAL64(entry)) {
                if (symbol.empty() && IMAGE_ORDINAL64(entry) == ordinal) return base + slot;
            } else if (!symbol.empty() && entry <= UINT32_MAX &&
                ImageStringEquals(base, size, entry + offsetof(IMAGE_IMPORT_BY_NAME, Name), symbol, false)) {
                return base + slot;
            }
        }
    }
    return 0;
}
ABC_NAMESPACE_END
