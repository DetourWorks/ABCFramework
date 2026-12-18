#include <abc/memory.hpp>

#include <abc/thread_local_value.hpp>

#include <Psapi.h>

#include <algorithm>
#include <array>
#include <cstring>
#include <cwchar>
#include <filesystem>
#include <fstream>
#include <limits>
#include <optional>
#include <vector>

namespace ABC_IMPL_NS::mem {
namespace {

// Per-thread proven regions expire after one second; copies still contain stale-page faults.
struct ProvenRange {
    std::uintptr_t base{};
    std::uintptr_t end{};
};

struct RangeCacheState {
    std::vector<ProvenRange> ranges;
    ProvenRange last{};
    ULONGLONG stamp_ms{};
};

constexpr ULONGLONG kRangeCacheTtlMs = 1000;
// A bound on growth, so a full-region scan (the dumper walks every region of the process) cannot
// turn this into an unbounded vector with an O(n) insert per region. Past the cap, regions are
// simply not remembered -- reads still take the checked path, which is what they did before.
constexpr std::size_t kRangeCacheCapacity = 1024;

// The core is manually mapped and cannot carry loader-managed static TLS, so per-thread state
// goes through FLS.  Declared at namespace scope: the mapper runs the PE entry point, so this
// constructor does run.
ThreadLocalObject<RangeCacheState> g_proven_ranges;

// True when the WHOLE range `[address, address + size)` lies inside ONE proven region.  Requiring
// a single region rather than merely "both ends are cached" matters: two ends in two different
// entries would leave the middle unverified, which is precisely the kind of gap this cache exists
// to not introduce.  Only read proofs are served from here: a writable page is writable only
// until the patch that widened it restores the original protection, which is shorter than the
// cache lifetime and invisible to this thread.
bool InProvenRange(RangeCacheState& state, std::uintptr_t address, std::size_t size) noexcept {
    const auto position = std::upper_bound(
        state.ranges.begin(), state.ranges.end(), address,
        [](std::uintptr_t value, const ProvenRange& range) { return value < range.base; });
    if (position == state.ranges.begin()) return false;
    const ProvenRange& range = *(position - 1);
    if (address < range.base || address + size > range.end) return false;
    state.last = range;
    return true;
}

// Records a region the caller has just proven readable.
void RememberProvenRange(RangeCacheState& state, std::uintptr_t base, std::uintptr_t end) {
    if (base >= end) return;
    state.last = {base, end};
    const auto position = std::lower_bound(
        state.ranges.begin(), state.ranges.end(), base,
        [](const ProvenRange& range, std::uintptr_t value) { return range.base < value; });
    if (position != state.ranges.end() && position->base == base) {
        position->end = (std::max)(position->end, end);
        return;
    }
    if (state.ranges.size() >= kRangeCacheCapacity) return;
    state.ranges.insert(position, ProvenRange{base, end});
}

// Cached read proofs may outlive page protection or mapped-file availability.
LONG MemoryAccessExceptionFilter(DWORD code) noexcept {
    return code == EXCEPTION_ACCESS_VIOLATION || code == EXCEPTION_GUARD_PAGE ||
        code == EXCEPTION_IN_PAGE_ERROR ? EXCEPTION_EXECUTE_HANDLER : EXCEPTION_CONTINUE_SEARCH;
}

// Isolated POD-only SEH boundary: contain memory access failures.
bool CopyGuarded(void* destination, const void* source, std::size_t size) noexcept {
    __try {
        std::memcpy(destination, source, size);
        return true;
    } __except (MemoryAccessExceptionFilter(::GetExceptionCode())) {
        return false;
    }
}

// The page-level facts a write has to respect.  A page that already allows writes needs no
// protection window at all, and a page that is not executable must not be handed the execute bit
// just because a patch is about to land in it: the window is only as wide as the copy needs.
bool IsExecutableProtection(DWORD protection) noexcept {
    const DWORD base = protection & 0xff;
    return base == PAGE_EXECUTE || base == PAGE_EXECUTE_READ ||
           base == PAGE_EXECUTE_READWRITE || base == PAGE_EXECUTE_WRITECOPY;
}

bool IsWritableProtection(DWORD protection) noexcept {
    if ((protection & PAGE_GUARD) != 0) return false;
    const DWORD base = protection & 0xff;
    return base == PAGE_READWRITE || base == PAGE_WRITECOPY ||
           base == PAGE_EXECUTE_READWRITE || base == PAGE_EXECUTE_WRITECOPY;
}

bool IsReadableProtection(DWORD protection) noexcept {
    if ((protection & PAGE_GUARD) != 0) return false;
    const DWORD base = protection & 0xff;
    return base == PAGE_READONLY || base == PAGE_READWRITE || base == PAGE_WRITECOPY ||
           base == PAGE_EXECUTE_READ || base == PAGE_EXECUTE_READWRITE ||
           base == PAGE_EXECUTE_WRITECOPY;
}

bool HasRange(std::uintptr_t address, std::size_t size, bool write, bool* executable = nullptr) {
    if (address == 0 || size == 0 || address > std::numeric_limits<std::uintptr_t>::max() - size) {
        return false;
    }
    const auto end = address + size;
    auto& state = g_proven_ranges.Get();
    const ULONGLONG now_ms = GetTickCount64();
    if (state.stamp_ms == 0 || now_ms - state.stamp_ms > kRangeCacheTtlMs) {
        state.ranges.clear();
        state.last = {};
        state.stamp_ms = now_ms;
    }
    // THE FAST PATH, for reads only.  A hit pays no kernel transition at all, which is the entire
    // point of the cache; a write always pays the queries because only a query taken after any
    // widened window closed can say the page is still writable.  A cached read proof says nothing
    // about executability, so a caller that asks for it takes the queries too.
    if (!write && executable == nullptr &&
        ((address >= state.last.base && end <= state.last.end) ||
            InProvenRange(state, address, size))) {
        return true;
    }
    bool any_executable = false;
    auto cursor = address;
    while (cursor < end) {
        MEMORY_BASIC_INFORMATION info{};
        if (VirtualQuery(reinterpret_cast<const void*>(cursor), &info, sizeof(info)) == 0 ||
            info.State != MEM_COMMIT || (info.Protect & (PAGE_GUARD | PAGE_NOACCESS)) != 0) {
            return false;
        }
        const bool readable = IsReadableProtection(info.Protect);
        const bool writable = IsWritableProtection(info.Protect);
        if (!readable || (write && !writable)) return false;
        any_executable = any_executable || IsExecutableProtection(info.Protect);
        const auto region_base = reinterpret_cast<std::uintptr_t>(info.BaseAddress);
        const auto region_end = region_base + info.RegionSize;
        if (region_end <= cursor) return false;
        // Remembered here, at the one place a region is actually proven readable, and from THIS
        // query: the whole region shares one protection, so proving the part the cursor is in
        // proves all of it.
        RememberProvenRange(state, region_base, region_end);
        cursor = std::min(region_end, end);
    }
    if (executable != nullptr) *executable = any_executable;
    return true;
}

template <typename T>
bool ReadLocal(std::uintptr_t address, T& output) {
    return address != 0 && CopyGuarded(&output, reinterpret_cast<const void*>(address), sizeof(output));
}

std::wstring BaseName(const std::wstring& path) {
    const auto slash = path.find_last_of(L"\\/");
    return slash == std::wstring::npos ? path : path.substr(slash + 1);
}

bool EqualInsensitive(std::wstring_view left, std::wstring_view right) {
    return left.size() == right.size() &&
           _wcsnicmp(left.data(), right.data(), left.size()) == 0;
}

struct ImageLayout final {
    std::size_t image_size{};
    std::vector<IMAGE_SECTION_HEADER> sections;
};

std::optional<ImageLayout> ReadMemoryImageLayout(const ModuleInfo& module) {
    IMAGE_DOS_HEADER dos{};
    if (!ReadLocal(module.base, dos) || dos.e_magic != IMAGE_DOS_SIGNATURE ||
        dos.e_lfanew <= 0 ||
        module.base > std::numeric_limits<std::uintptr_t>::max() -
            static_cast<std::uintptr_t>(dos.e_lfanew)) {
        return std::nullopt;
    }
    const auto nt_address = module.base + static_cast<std::uintptr_t>(dos.e_lfanew);
    IMAGE_NT_HEADERS64 nt{};
    if (!ReadLocal(nt_address, nt) || nt.Signature != IMAGE_NT_SIGNATURE ||
        nt.OptionalHeader.Magic != IMAGE_NT_OPTIONAL_HDR64_MAGIC ||
        nt.FileHeader.NumberOfSections > 96) {
        return std::nullopt;
    }

    const auto section_address = nt_address + sizeof(DWORD) + sizeof(IMAGE_FILE_HEADER) +
        nt.FileHeader.SizeOfOptionalHeader;
    ImageLayout layout;
    layout.image_size = nt.OptionalHeader.SizeOfImage;
    layout.sections.reserve(nt.FileHeader.NumberOfSections);
    for (unsigned index = 0; index < nt.FileHeader.NumberOfSections; ++index) {
        IMAGE_SECTION_HEADER header{};
        if (!ReadLocal(section_address + index * sizeof(header), header)) {
            return std::nullopt;
        }
        layout.sections.push_back(header);
    }
    return layout;
}

std::optional<ImageLayout> ReadFileImageLayout(const std::wstring& path) {
    if (path.empty()) return std::nullopt;
    std::ifstream stream(std::filesystem::path(path), std::ios::binary);
    if (!stream) return std::nullopt;

    IMAGE_DOS_HEADER dos{};
    stream.read(reinterpret_cast<char*>(&dos), sizeof(dos));
    if (!stream || dos.e_magic != IMAGE_DOS_SIGNATURE || dos.e_lfanew <= 0) {
        return std::nullopt;
    }
    stream.seekg(dos.e_lfanew, std::ios::beg);
    IMAGE_NT_HEADERS64 nt{};
    stream.read(reinterpret_cast<char*>(&nt), sizeof(nt));
    if (!stream || nt.Signature != IMAGE_NT_SIGNATURE ||
        nt.OptionalHeader.Magic != IMAGE_NT_OPTIONAL_HDR64_MAGIC ||
        nt.FileHeader.NumberOfSections > 96) {
        return std::nullopt;
    }

    const std::streamoff section_offset = static_cast<std::streamoff>(dos.e_lfanew) +
        sizeof(DWORD) + sizeof(IMAGE_FILE_HEADER) + nt.FileHeader.SizeOfOptionalHeader;
    stream.seekg(section_offset, std::ios::beg);
    if (!stream) return std::nullopt;
    ImageLayout layout;
    layout.image_size = nt.OptionalHeader.SizeOfImage;
    layout.sections.resize(nt.FileHeader.NumberOfSections);
    stream.read(
        reinterpret_cast<char*>(layout.sections.data()),
        static_cast<std::streamsize>(layout.sections.size() * sizeof(IMAGE_SECTION_HEADER)));
    return stream ? std::optional<ImageLayout>(std::move(layout)) : std::nullopt;
}

}  // namespace

std::vector<ModuleInfo> EnumerateModules() {
    std::vector<HMODULE> handles(256);
    DWORD needed{};
    while (true) {
        if (!K32EnumProcessModules(
                GetCurrentProcess(), handles.data(),
                static_cast<DWORD>(handles.size() * sizeof(HMODULE)), &needed)) {
            return {};
        }
        if (needed <= handles.size() * sizeof(HMODULE)) {
            handles.resize(needed / sizeof(HMODULE));
            break;
        }
        handles.resize(needed / sizeof(HMODULE) + 16);
    }

    std::vector<ModuleInfo> modules;
    modules.reserve(handles.size());
    for (const auto handle : handles) {
        MODULEINFO native{};
        std::array<wchar_t, 32768> path{};
        if (!K32GetModuleInformation(GetCurrentProcess(), handle, &native, sizeof(native))) {
            continue;
        }
        const DWORD length = K32GetModuleFileNameExW(
            GetCurrentProcess(), handle, path.data(), static_cast<DWORD>(path.size()));
        ModuleInfo module;
        module.path.assign(path.data(), length);
        module.name = BaseName(module.path);
        module.base = reinterpret_cast<std::uintptr_t>(native.lpBaseOfDll);
        module.size = native.SizeOfImage;
        modules.push_back(std::move(module));
    }
    std::sort(modules.begin(), modules.end(), [](const auto& left, const auto& right) {
        return left.base < right.base;
    });
    return modules;
}

std::optional<ModuleInfo> DescribeModuleHandle(HMODULE handle) {
    if (handle == nullptr) return std::nullopt;
    MODULEINFO native{};
    if (!K32GetModuleInformation(GetCurrentProcess(), handle, &native, sizeof(native))) {
        return std::nullopt;
    }
    std::wstring path(512, L'\0');
    while (true) {
        const DWORD length = K32GetModuleFileNameExW(
            GetCurrentProcess(), handle, path.data(), static_cast<DWORD>(path.size()));
        if (length == 0) {
            path.clear();
            break;
        }
        if (length < path.size() - 1) {
            path.resize(length);
            break;
        }
        if (path.size() >= 32768) {
            path.resize(length);
            break;
        }
        path.resize((std::min)(path.size() * 2, std::size_t{32768}));
    }
    ModuleInfo module;
    module.path = std::move(path);
    module.name = BaseName(module.path);
    module.base = reinterpret_cast<std::uintptr_t>(native.lpBaseOfDll);
    module.size = native.SizeOfImage;
    return module;
}

std::optional<ModuleInfo> FindModule(std::wstring_view name) {
    if (name.empty()) {
        if (auto direct = DescribeModuleHandle(GetModuleHandleW(nullptr))) {
            return direct;
        }
        const auto modules = EnumerateModules();
        const auto main_base = reinterpret_cast<std::uintptr_t>(GetModuleHandleW(nullptr));
        const auto main_module = std::find_if(modules.begin(), modules.end(), [&](const auto& module) {
            return module.base == main_base;
        });
        return main_module == modules.end() ? std::nullopt : std::optional<ModuleInfo>(*main_module);
    }
    if (name.find_first_of(L"\\/") == std::wstring_view::npos) {
        std::wstring owned(name);
        if (auto direct = DescribeModuleHandle(GetModuleHandleW(owned.c_str()))) {
            if (EqualInsensitive(direct->name, name)) {
                return direct;
            }
        }
    }
    const auto modules = EnumerateModules();
    for (const auto& module : modules) {
        if (EqualInsensitive(module.name, name) || EqualInsensitive(module.path, name)) {
            return module;
        }
    }
    return std::nullopt;
}

std::vector<SectionInfo> EnumerateSections(const ModuleInfo& module) {
    auto layout = ReadMemoryImageLayout(module);
    if (!layout) layout = ReadFileImageLayout(module.path);
    if (!layout) return {};
    const std::size_t image_size = module.size != 0 ? module.size : layout->image_size;
    std::vector<SectionInfo> sections;
    sections.reserve(layout->sections.size());
    for (const IMAGE_SECTION_HEADER& header : layout->sections) {
        std::array<char, IMAGE_SIZEOF_SHORT_NAME + 1> name{};
        std::memcpy(name.data(), header.Name, IMAGE_SIZEOF_SHORT_NAME);
        const auto offset = static_cast<std::size_t>(header.VirtualAddress);
        const auto size = static_cast<std::size_t>(header.Misc.VirtualSize);
        if (offset >= image_size) continue;
        sections.push_back({
            name.data(), module.base + offset, std::min(size, image_size - offset),
            header.Characteristics});
    }
    return sections;
}

std::vector<RegionInfo> EnumerateRegions(const ModuleInfo& module) {
    std::vector<RegionInfo> regions;
    const auto end = module.base + module.size;
    auto cursor = module.base;
    while (cursor < end) {
        MEMORY_BASIC_INFORMATION info{};
        if (VirtualQuery(reinterpret_cast<const void*>(cursor), &info, sizeof(info)) == 0 ||
            info.RegionSize == 0) {
            break;
        }
        const auto base = reinterpret_cast<std::uintptr_t>(info.BaseAddress);
        const auto region_end = base + info.RegionSize;
        const auto clipped_end = std::min(region_end, end);
        regions.push_back({base, clipped_end - base, info.State, info.Protect, info.Type});
        if (region_end <= cursor) {
            break;
        }
        cursor = region_end;
    }
    return regions;
}

std::vector<RegionInfo> EnumerateProcessRegions() {
    std::vector<RegionInfo> regions;
    auto cursor = std::uintptr_t{0};
    // VirtualQuery walks the address space one region at a time, and returns 0
    // once we run past the highest reservation -- the natural loop terminator.
    // Advancing by RegionSize means the call count is the number of distinct
    // regions, not the size of the address
    // space, so this is cheap even though it looks like it scans 128 TB.
    while (true) {
        MEMORY_BASIC_INFORMATION info{};
        if (VirtualQuery(reinterpret_cast<const void*>(cursor), &info, sizeof(info)) == 0 ||
            info.RegionSize == 0) {
            break;
        }
        const auto base = reinterpret_cast<std::uintptr_t>(info.BaseAddress);
        if (info.State == MEM_COMMIT) {
            regions.push_back({base, info.RegionSize, info.State, info.Protect, info.Type});
        }
        const auto next = base + info.RegionSize;
        if (next <= cursor) {
            break;
        }
        cursor = next;
    }
    return regions;
}

std::vector<std::uintptr_t> ScanSection(
    const ModuleInfo& module,
    std::string_view section_name,
    const Pattern& pattern,
    std::size_t limit) {
    const auto sections = EnumerateSections(module);
    const auto found = std::find_if(sections.begin(), sections.end(), [&](const auto& section) {
        return section.name == section_name;
    });
    if (found == sections.end() || found->virtual_size == 0) {
        return {};
    }
    return ScanSection(*found, pattern, limit);
}

namespace {
// A live module can keep pages the loader or the game leaves inaccessible (PAGE_NOACCESS, guard,
// or uncommitted). Scanning walks the range region by region and skips those pages instead of
// failing the whole section, coalescing adjacent readable regions into one span so a pattern
// crossing a region boundary still matches. Scanning never changes any page protection.
// Pattern's implementation uses /EHa so its temporary allocations unwind on these faults.
bool GuardedCall(void (*fn)(void*), void* context) {
    __try {
        fn(context);
        return true;
    } __except (MemoryAccessExceptionFilter(::GetExceptionCode())) {
        return false;
    }
}

template <typename Fn>
bool GuardedInvoke(Fn&& fn) {
    auto* ptr = &fn;
    using Ptr = decltype(ptr);
    return GuardedCall(
        [](void* context) { (*static_cast<Ptr>(context))(); },
        const_cast<void*>(static_cast<const void*>(ptr)));
}

template <typename Visit>
void ForEachReadableSpan(std::uintptr_t base, std::size_t size, Visit&& visit) {
    if (base == 0 || size == 0 ||
        size > (~std::uintptr_t{0}) - base) {
        return;
    }
    const auto end = base + size;
    auto cursor = base;
    std::uintptr_t span_base{};
    while (cursor < end) {
        MEMORY_BASIC_INFORMATION info{};
        if (VirtualQuery(reinterpret_cast<const void*>(cursor), &info, sizeof(info)) == 0) break;
        const auto region_end = reinterpret_cast<std::uintptr_t>(info.BaseAddress) + info.RegionSize;
        if (region_end <= cursor) break;
        const auto stop = (std::min)(region_end, end);
        const bool readable = info.State == MEM_COMMIT && (info.Protect & PAGE_GUARD) == 0 &&
                              IsReadableProtection(info.Protect);
        if (readable) {
            if (span_base == 0) span_base = cursor;
        } else if (span_base != 0) {
            if (!visit(span_base, cursor - span_base)) return;
            span_base = 0;
        }
        cursor = stop;
    }
    if (span_base != 0) (void)visit(span_base, cursor - span_base);
}
}  // namespace

std::vector<std::uintptr_t> ScanSection(
    const SectionInfo& section,
    const Pattern& pattern,
    std::size_t limit) {
    std::vector<std::uintptr_t> addresses;
    if (section.virtual_size == 0 || limit == 0) return addresses;
    ForEachReadableSpan(section.base, section.virtual_size,
        [&](std::uintptr_t span_base, std::size_t span_size) {
            if (addresses.size() >= limit) return false;
            std::vector<std::size_t> offsets;
            if (!GuardedInvoke([&] {
                    const auto* const mapped = reinterpret_cast<const std::uint8_t*>(span_base);
                    offsets = pattern.FindAll(
                        std::span<const std::uint8_t>(mapped, span_size),
                        limit - addresses.size());
                })) {
                return true;
            }
            for (const auto offset : offsets) {
                addresses.push_back(span_base + offset);
            }
            return addresses.size() < limit;
        });
    return addresses;
}

std::vector<std::vector<std::uintptr_t>> ScanSectionBatch(
    const SectionInfo& section,
    std::span<const Pattern> patterns,
    std::size_t limit) {
    std::vector<std::vector<std::uintptr_t>> addresses(patterns.size());
    if (patterns.empty() || section.virtual_size == 0 || limit == 0) return addresses;
    std::size_t remaining_patterns = patterns.size();
    ForEachReadableSpan(section.base, section.virtual_size,
        [&](std::uintptr_t span_base, std::size_t span_size) {
            if (remaining_patterns == 0) return false;
            std::vector<std::vector<std::size_t>> offsets;
            if (!GuardedInvoke([&] {
                    const auto* const mapped = reinterpret_cast<const std::uint8_t*>(span_base);
                    offsets = Pattern::FindAllBatch(
                        std::span<const std::uint8_t>(mapped, span_size), patterns, limit);
                })) {
                return true;
            }
            for (std::size_t index = 0; index < offsets.size(); ++index) {
                auto& dst = addresses[index];
                if (dst.size() >= limit) continue;
                for (const auto offset : offsets[index]) {
                    dst.push_back(span_base + offset);
                    if (dst.size() >= limit) {
                        --remaining_patterns;
                        break;
                    }
                }
            }
            return remaining_patterns > 0;
        });
    return addresses;
}

std::vector<std::uintptr_t> ScanExecutableSections(
    const ModuleInfo& module,
    const Pattern& pattern,
    std::size_t limit) {
    std::vector<std::uintptr_t> addresses;
    if (limit == 0) return addresses;
    for (const auto& section : EnumerateSections(module)) {
        if (addresses.size() >= limit) break;
        if ((section.characteristics & IMAGE_SCN_MEM_EXECUTE) == 0 || section.virtual_size == 0) {
            continue;
        }
        ForEachReadableSpan(section.base, section.virtual_size,
            [&](std::uintptr_t span_base, std::size_t span_size) {
                if (addresses.size() >= limit) return false;
                std::vector<std::size_t> offsets;
                if (!GuardedInvoke([&] {
                        const auto* const mapped = reinterpret_cast<const std::uint8_t*>(span_base);
                        offsets = pattern.FindAll(
                            std::span<const std::uint8_t>(mapped, span_size),
                            limit - addresses.size());
                    })) {
                    return true;
                }
                for (const auto offset : offsets) {
                    addresses.push_back(span_base + offset);
                }
                return addresses.size() < limit;
            });
    }
    return addresses;
}

std::optional<std::uintptr_t> ResolveRipRelative(
    std::uintptr_t instruction,
    std::size_t displacement_offset,
    std::size_t instruction_size,
    std::ptrdiff_t addend) {
    std::int32_t displacement{};
    if (!ReadLocal(instruction + displacement_offset, displacement)) {
        return std::nullopt;
    }
    return instruction + instruction_size + displacement + addend;
}

std::optional<std::vector<std::uint8_t>> ReadMemory(std::uintptr_t address, std::size_t size) {
    if (size == 0 || size > 4096) return std::nullopt;
    std::vector<std::uint8_t> bytes(size);
    if (!ReadMemoryInto(address, bytes.data(), size)) return std::nullopt;
    return bytes;
}

bool ReadMemoryInto(std::uintptr_t address, void* destination, std::size_t size) {
    if (destination == nullptr || !HasRange(address, size, false)) return false;
    // Preserve the original hot read's direct copy and keep stale-page faults contained.
    __try {
        std::memcpy(destination, reinterpret_cast<const void*>(address), size);
        return true;
    } __except (MemoryAccessExceptionFilter(::GetExceptionCode())) {
        return false;
    }
}

bool WriteMemory(std::uintptr_t address, const void* source, std::size_t size) {
    bool executable = false;
    if (source == nullptr || !HasRange(address, size, true, &executable)) return false;
    SIZE_T written{};
    const bool result = WriteProcessMemory(
                            GetCurrentProcess(), reinterpret_cast<void*>(address), source, size,
                            &written) != FALSE &&
                        written == size;
    // The instruction cache only holds decoded copies of code: a write into a data page has
    // nothing to invalidate.
    if (written != 0 && executable) {
        FlushInstructionCache(GetCurrentProcess(), reinterpret_cast<void*>(address), written);
    }
    return result;
}

bool PatchMemory(std::uintptr_t address, const void* source, std::size_t size) {
    if (source == nullptr || address == 0 || size == 0 ||
        address > std::numeric_limits<std::uintptr_t>::max() - size) {
        return false;
    }
    struct ProtectedSpan {
        void* address{};
        std::size_t size{};
        DWORD previous{};
        bool executable{};
        // A span is widened only when it is not writable as found, and restored only when the
        // widening actually happened: a failed VirtualProtect leaves the protection as it was.
        bool window{};
        bool changed{};
    };
    // Plan every span before the first protection changes, so a throwing push_back cannot leave a
    // widened page whose restoring span was never recorded.
    std::vector<ProtectedSpan> spans;
    bool any_executable = false;
    const auto end = address + size;
    auto cursor = address;
    while (cursor < end) {
        MEMORY_BASIC_INFORMATION info{};
        if (VirtualQuery(reinterpret_cast<const void*>(cursor), &info, sizeof(info)) == 0) {
            return false;
        }
        const auto region_end = reinterpret_cast<std::uintptr_t>(info.BaseAddress) + info.RegionSize;
        // Every page is validated here from the same query the span is built from: committed,
        // readable, not guarded, and inside a region that actually contains the cursor.  There is
        // no cached proof in this path, so a page that lost its access is refused.
        if (info.State != MEM_COMMIT || !IsReadableProtection(info.Protect) ||
            (info.Protect & PAGE_NOACCESS) != 0 || region_end <= cursor) {
            return false;
        }
        const auto span_size = std::min(region_end, end) - cursor;
        const bool executable = IsExecutableProtection(info.Protect);
        spans.push_back(ProtectedSpan{reinterpret_cast<void*>(cursor), span_size, 0, executable,
            !IsWritableProtection(info.Protect), false});
        any_executable = any_executable || executable;
        cursor += span_size;
    }
    // Compare the live bytes only after the planning queries validated every page: a page that has
    // been guarded or released since is refused above, so the compare cannot be the first access.
    // A site that already holds the requested bytes needs no protection window, no store and no
    // flush.  Both sides go through the guarded copy: a caller-supplied source pointer can be as
    // invalid as the destination, and a fault there has to come back as a refusal.
    {
        std::array<std::uint8_t, 256> current{};
        std::array<std::uint8_t, 256> wanted{};
        bool holds = true;
        for (std::size_t offset = 0; offset < size; offset += current.size()) {
            const auto chunk = std::min(current.size(), size - offset);
            if (!CopyGuarded(current.data(), reinterpret_cast<const void*>(address + offset), chunk) ||
                !CopyGuarded(wanted.data(), static_cast<const std::uint8_t*>(source) + offset,
                    chunk)) {
                return false;
            }
            if (std::memcmp(current.data(), wanted.data(), chunk) != 0) {
                holds = false;
                break;
            }
        }
        if (holds) return true;
    }
    const auto restore = [&spans]() {
        bool restored = true;
        for (auto iterator = spans.rbegin(); iterator != spans.rend(); ++iterator) {
            if (!iterator->changed) continue;
            DWORD ignored{};
            restored = VirtualProtect(iterator->address, iterator->size, iterator->previous,
                           &ignored) != FALSE && restored;
        }
        return restored;
    };
    for (auto& span : spans) {
        if (!span.window) continue;
        if (!VirtualProtect(span.address, span.size,
                span.executable ? PAGE_EXECUTE_READWRITE : PAGE_READWRITE, &span.previous)) {
            restore();
            return false;
        }
        span.changed = true;
    }
    SIZE_T written{};
    const bool wrote = WriteProcessMemory(
                           GetCurrentProcess(), reinterpret_cast<void*>(address), source, size,
                           &written) != FALSE &&
                       written == size;
    const bool restored = restore();
    // The instruction cache only holds decoded copies of code: flushing it after a data patch
    // reports work that was never needed, and the flush belongs after the page is back to the
    // protection it had before the write.
    if (written != 0 && any_executable) {
        FlushInstructionCache(
            GetCurrentProcess(), reinterpret_cast<void*>(address), written);
    }
    return wrote && restored;
}

bool ProtectMemory(std::uintptr_t address, std::size_t size, DWORD protection, DWORD& previous) {
    if (address == 0 || size == 0) return false;
    if (!VirtualProtect(reinterpret_cast<void*>(address), size, protection, &previous)) return false;
    // A page that just became executable is about to be read as code, so the instruction cache
    // is flushed here as well: whoever wrote those bytes earlier could not have known they would
    // be executed.
    if (IsExecutableProtection(protection)) {
        FlushInstructionCache(GetCurrentProcess(), reinterpret_cast<void*>(address), size);
    }
    // A page that lost read access or became guarded must not keep this thread's read proof, or
    // the next checked read would be answered from the cache without asking the system.
    if (!IsReadableProtection(protection)) {
        auto& state = g_proven_ranges.Get();
        state.ranges.clear();
        state.last = {};
    }
    return true;
}

void* AllocateMemory(std::size_t size, DWORD protection) {
    if (size == 0) return nullptr;
    return VirtualAlloc(nullptr, size, MEM_COMMIT | MEM_RESERVE, protection);
}

bool FreeMemory(void* address) {
    return address != nullptr && VirtualFree(address, 0, MEM_RELEASE) != FALSE;
}

std::optional<std::uintptr_t> ResolvePointerChain(
    std::uintptr_t base,
    const std::ptrdiff_t* offsets,
    std::size_t count) {
    if (base == 0 || (count != 0 && offsets == nullptr) || count > 64) return std::nullopt;
    auto current = base;
    for (std::size_t index = 0; index < count; ++index) {
        std::uintptr_t next{};
        if (!ReadMemoryInto(current, &next, sizeof(next)) || next == 0) return std::nullopt;
        const auto offset = offsets[index];
        if (offset >= 0) {
            const auto magnitude = static_cast<std::uintptr_t>(offset);
            if (next > std::numeric_limits<std::uintptr_t>::max() - magnitude) return std::nullopt;
            current = next + magnitude;
        } else {
            const auto magnitude = std::uintptr_t{0} - static_cast<std::uintptr_t>(offset);
            if (next < magnitude) return std::nullopt;
            current = next - magnitude;
        }
    }
    return current;
}

std::string ProtectionName(DWORD protection) {
    if (protection == 0) return "none";
    const DWORD base = protection & 0xff;
    std::string result;
    switch (base) {
    case PAGE_NOACCESS: result = "noaccess"; break;
    case PAGE_READONLY: result = "r"; break;
    case PAGE_READWRITE: result = "rw"; break;
    case PAGE_WRITECOPY: result = "wc"; break;
    case PAGE_EXECUTE: result = "x"; break;
    case PAGE_EXECUTE_READ: result = "rx"; break;
    case PAGE_EXECUTE_READWRITE: result = "rwx"; break;
    case PAGE_EXECUTE_WRITECOPY: result = "xwc"; break;
    default: result = "unknown"; break;
    }
    if ((protection & PAGE_GUARD) != 0) result += "|guard";
    if ((protection & PAGE_NOCACHE) != 0) result += "|nocache";
    if ((protection & PAGE_WRITECOMBINE) != 0) result += "|writecombine";
    return result;
}

std::string StateName(DWORD state) {
    switch (state) {
    case MEM_COMMIT: return "commit";
    case MEM_RESERVE: return "reserve";
    case MEM_FREE: return "free";
    default: return "unknown";
    }
}

std::string TypeName(DWORD type) {
    switch (type) {
    case MEM_IMAGE: return "image";
    case MEM_MAPPED: return "mapped";
    case MEM_PRIVATE: return "private";
    default: return "unknown";
    }
}

}  // namespace ABC_IMPL_NS::mem
