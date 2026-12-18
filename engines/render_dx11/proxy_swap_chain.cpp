#include <abc/render/dx11/proxy_swap_chain.hpp>

#include <Windows.h>
#include <Psapi.h>

#include <array>
#include <cstddef>
#include <cstdint>
#include <cwchar>
#include <string_view>

ABC_NAMESPACE_BEGIN
namespace render::dx11 {
namespace {

// MSVC's decorated RTTI name of the bridge class. It is stored without
// encryption in OptiScaler, so it can be matched as plain bytes.
constexpr std::string_view kBridgeTypeName = ".?AVDx11wDx12SC@@";
// std::type_info's vtable pointer and the undecorated-name cache precede it.
constexpr std::size_t kTypeNameOffset = 16;
// IDXGISwapChain3::ResizeBuffers1, the highest slot the renderer hooks.
constexpr std::size_t kLastSlot = 39;
// The NT headers must lie in the first page, the only part of an image sure to be mapped.
constexpr std::size_t kHeaderPage = 4096;
// OptiScaler is about 26 MB; anything far larger cannot be it.
constexpr std::size_t kMaximumImageSize = 128U * 1024U * 1024U;

// x64 _RTTICompleteObjectLocator; every reference is relative to the image.
struct ObjectLocator final {
    std::uint32_t signature;
    std::uint32_t offset;
    std::uint32_t constructor_offset;
    std::uint32_t type;
    std::uint32_t hierarchy;
    std::uint32_t self;
};

struct Image final {
    const std::byte* base{};
    std::size_t size{};
    const IMAGE_SECTION_HEADER* sections{};
    std::size_t section_count{};
};

bool ReadImage(const HMODULE module, Image& image) noexcept {
    const auto* const base = reinterpret_cast<const std::byte*>(module);
    const auto* const dos = reinterpret_cast<const IMAGE_DOS_HEADER*>(base);
    if (dos->e_magic != IMAGE_DOS_SIGNATURE || dos->e_lfanew <= 0 ||
        static_cast<std::size_t>(dos->e_lfanew) > kHeaderPage - sizeof(IMAGE_NT_HEADERS64)) return false;
    const auto* const nt = reinterpret_cast<const IMAGE_NT_HEADERS64*>(base + dos->e_lfanew);
    if (nt->Signature != IMAGE_NT_SIGNATURE ||
        nt->OptionalHeader.Magic != IMAGE_NT_OPTIONAL_HDR64_MAGIC) return false;
    image.base = base;
    image.size = nt->OptionalHeader.SizeOfImage;
    image.sections = IMAGE_FIRST_SECTION(nt);
    image.section_count = nt->FileHeader.NumberOfSections;
    const std::size_t headers = nt->OptionalHeader.SizeOfHeaders;
    const auto section_end = static_cast<std::size_t>(
        reinterpret_cast<const std::byte*>(image.sections + image.section_count) - base);
    return image.size <= kMaximumImageSize && headers <= image.size && section_end <= headers;
}

// Visits the committed parts of every data section.
template <typename Visit>
bool VisitData(const Image& image, const Visit& visit) noexcept {
    for (std::size_t index = 0; index < image.section_count; ++index) {
        const auto& section = image.sections[index];
        if ((section.Characteristics & IMAGE_SCN_MEM_EXECUTE) != 0 ||
            (section.Characteristics & IMAGE_SCN_MEM_READ) == 0 ||
            section.VirtualAddress >= image.size) continue;
        const std::byte* cursor = image.base + section.VirtualAddress;
        std::size_t left = section.Misc.VirtualSize;
        if (left > image.size - section.VirtualAddress) left = image.size - section.VirtualAddress;
        while (left != 0) {
            MEMORY_BASIC_INFORMATION region{};
            if (VirtualQuery(cursor, &region, sizeof(region)) == 0) break;
            const auto available = static_cast<std::size_t>(
                static_cast<const std::byte*>(region.BaseAddress) + region.RegionSize - cursor);
            const std::size_t size = available < left ? available : left;
            if (region.State == MEM_COMMIT &&
                (region.Protect & (PAGE_NOACCESS | PAGE_GUARD)) == 0 &&
                visit(cursor, size)) return true;
            cursor += size;
            left -= size;
        }
    }
    return false;
}

bool Executable(const Image& image, const void* const address) noexcept {
    const auto* const value = static_cast<const std::byte*>(address);
    if (value < image.base || value >= image.base + image.size) return false;
    const auto offset = static_cast<std::size_t>(value - image.base);
    for (std::size_t index = 0; index < image.section_count; ++index) {
        const auto& section = image.sections[index];
        if (offset >= section.VirtualAddress &&
            offset - section.VirtualAddress < section.Misc.VirtualSize) {
            return (section.Characteristics & IMAGE_SCN_MEM_EXECUTE) != 0;
        }
    }
    return false;
}

void* const* FindVtable(const Image& image) noexcept {
    const std::byte* name{};
    VisitData(image, [&](const std::byte* const data, const std::size_t size) {
        const std::string_view text(reinterpret_cast<const char*>(data), size);
        for (auto at = text.find(kBridgeTypeName); at != std::string_view::npos;
             at = text.find(kBridgeTypeName, at + 1)) {
            const std::size_t end = at + kBridgeTypeName.size();
            if (at < kTypeNameOffset || end >= size || text[end] != '\0') continue;
            name = data + at;
            return true;
        }
        return false;
    });
    if (name == nullptr) return nullptr;
    const auto type = static_cast<std::uint32_t>(name - kTypeNameOffset - image.base);

    const ObjectLocator* locator{};
    VisitData(image, [&](const std::byte* const data, const std::size_t size) {
        for (std::size_t at = 0; at + sizeof(ObjectLocator) <= size; at += alignof(ObjectLocator)) {
            const auto* const candidate = reinterpret_cast<const ObjectLocator*>(data + at);
            if (candidate->type != type || candidate->signature != 1 || candidate->offset != 0 ||
                candidate->self != static_cast<std::uint32_t>(data + at - image.base)) continue;
            locator = candidate;
            return true;
        }
        return false;
    });
    if (locator == nullptr) return nullptr;

    // The slot in front of a vtable points at its locator.
    void* const* table{};
    VisitData(image, [&](const std::byte* const data, const std::size_t size) {
        constexpr std::size_t kNeeded = (kLastSlot + 2) * sizeof(void*);
        for (std::size_t at = 0; at + kNeeded <= size; at += sizeof(void*)) {
            auto* const slots = reinterpret_cast<void* const*>(data + at);
            if (slots[0] != locator) continue;
            bool functions = true;
            for (std::size_t slot = 1; functions && slot <= kLastSlot + 1; ++slot) {
                functions = Executable(image, slots[slot]);
            }
            if (!functions) continue;
            table = slots + 1;
            return true;
        }
        return false;
    });
    return table;
}

// Nothing here is worth losing the game over, and a module that protects itself
// can change its pages at any time.
void* const* FindVtableGuarded(const HMODULE module) noexcept {
    __try {
        Image image;
        return ReadImage(module, image) ? FindVtable(image) : nullptr;
    } __except (EXCEPTION_EXECUTE_HANDLER) {
        return nullptr;
    }
}

}  // namespace

ProxySwapChainBridge FindProxySwapChainBridge() noexcept {
    // OptiScaler is loaded from the game folder under whichever system DLL
    // name the user picked, so the folder identifies it and the name does not.
    // Subfolders hold the anti-cheat and the game's plugins, never OptiScaler.
    std::array<wchar_t, 1024> folder{};
    const DWORD length = GetModuleFileNameW(
        nullptr, folder.data(), static_cast<DWORD>(folder.size()));
    if (length == 0 || length >= folder.size()) return {};
    wchar_t* const separator = std::wcsrchr(folder.data(), L'\\');
    if (separator == nullptr) return {};
    const auto folder_length = static_cast<std::size_t>(separator - folder.data()) + 1;

    std::array<HMODULE, 1024> modules{};
    DWORD needed{};
    if (!K32EnumProcessModules(GetCurrentProcess(), modules.data(),
            static_cast<DWORD>(sizeof(modules)), &needed)) return {};
    std::size_t count = needed / sizeof(HMODULE);
    if (count > modules.size()) count = modules.size();
    // The first module is the game's executable.
    for (std::size_t index = 1; index < count; ++index) {
        std::array<wchar_t, 1024> path{};
        const DWORD size = GetModuleFileNameW(
            modules[index], path.data(), static_cast<DWORD>(path.size()));
        if (size == 0 || size >= path.size() ||
            _wcsnicmp(path.data(), folder.data(), folder_length) != 0 ||
            std::wcschr(path.data() + folder_length, L'\\') != nullptr) continue;
        // Holds the module while its sections are read.
        HMODULE held{};
        if (!GetModuleHandleExW(GET_MODULE_HANDLE_EX_FLAG_FROM_ADDRESS,
                reinterpret_cast<LPCWSTR>(modules[index]), &held)) continue;
        void* const* const table = FindVtableGuarded(held);
        // A matching module stays held: its functions are about to be hooked.
        if (table != nullptr) return {table, held};
        FreeLibrary(held);
    }
    return {};
}

} // namespace render::dx11
ABC_NAMESPACE_END
