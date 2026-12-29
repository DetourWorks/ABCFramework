#include <abc/brand_config.hpp>
#include <abc/launcher_config.hpp>
#include <abc/launcher/process_name_policy.hpp>
#include "abc/launcher/manual_map.hpp"

#include <abc/brand_abi_aliases.hpp>

#include <TlHelp32.h>
#include <Psapi.h>
#include <objbase.h>
#include <taskschd.h>
#include <winternl.h>
#include <wrl/client.h>

#include <algorithm>
#include <array>
#include <atomic>
#include <cstddef>
#include <cstring>
#include <cstdio>
#include <cwchar>
#include <cwctype>
#include <fstream>
#include <limits>
#include <map>
#include <memory>
#include <mutex>
#include <optional>
#include <set>
#include <span>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

extern "C" void ABC_BRAND_SYMBOL(RemoteBootstrapBegin)();
extern "C" void ABC_BRAND_SYMBOL(RemoteBootstrapEnd)();

ABC_NAMESPACE_BEGIN
namespace launcher {
namespace {

constexpr DWORD kAttachProcessAccess =
    PROCESS_QUERY_INFORMATION | PROCESS_VM_OPERATION | PROCESS_VM_READ |
    PROCESS_VM_WRITE | PROCESS_CREATE_THREAD;
#include "manual_map_common_handles.inc"

struct RemoteBootstrapContext final {
    std::uint64_t image_base{};
    std::uint64_t exception_table{};
    std::uint32_t exception_count{};
    std::uint32_t reserved{};
    std::uint64_t rtl_add_function_table{};
    std::uint64_t rtl_delete_function_table{};
    std::uint64_t tls_callbacks{};
    std::uint64_t entry_point{};
    std::uint64_t core_start{};
    std::uint64_t start_info{};
    std::uint32_t bootstrap_error{};
    std::uint32_t runtime_start_error{};
    std::uint32_t unwind_registered{};
    std::uint32_t reserved2{};
};

static_assert(offsetof(RemoteBootstrapContext, image_base) == 0);
static_assert(offsetof(RemoteBootstrapContext, exception_table) == 8);
static_assert(offsetof(RemoteBootstrapContext, exception_count) == 16);
static_assert(offsetof(RemoteBootstrapContext, rtl_add_function_table) == 24);
static_assert(offsetof(RemoteBootstrapContext, rtl_delete_function_table) == 32);
static_assert(offsetof(RemoteBootstrapContext, tls_callbacks) == 40);
static_assert(offsetof(RemoteBootstrapContext, entry_point) == 48);
static_assert(offsetof(RemoteBootstrapContext, core_start) == 56);
static_assert(offsetof(RemoteBootstrapContext, start_info) == 64);
static_assert(offsetof(RemoteBootstrapContext, bootstrap_error) == 72);
static_assert(offsetof(RemoteBootstrapContext, runtime_start_error) == 76);
static_assert(offsetof(RemoteBootstrapContext, unwind_registered) == 80);

#include "manual_map_common_types.inc"

// Dependency file names reach the diagnostics as UTF-8; widening to the ANSI code page would
// mangle any name the installation path spells outside it.
std::string WideUtf8(const std::wstring_view value) {
    if (value.empty()) return {};
    const int size = WideCharToMultiByte(CP_UTF8, WC_ERR_INVALID_CHARS, value.data(),
        static_cast<int>(value.size()), nullptr, 0, nullptr, nullptr);
    if (size <= 0) return {};
    std::string result(static_cast<std::size_t>(size), '\0');
    if (WideCharToMultiByte(CP_UTF8, WC_ERR_INVALID_CHARS, value.data(),
            static_cast<int>(value.size()), result.data(), size, nullptr, nullptr) != size)
        return {};
    return result;
}

#include "manual_map_common_process.inc"

#include "manual_map_common_launcher_snapshot.inc"
// An existing launcher may refuse termination or exit
// during enumeration. Neither prevents a new launch and target capture.
#include "manual_map_common_cleanup.inc"
using NtCreateSectionFn = NTSTATUS(NTAPI*)(
    PHANDLE, ACCESS_MASK, PVOID, PLARGE_INTEGER, ULONG, ULONG, HANDLE);
using NtMapViewOfSectionFn = NTSTATUS(NTAPI*)(
    HANDLE, HANDLE, PVOID*, ULONG_PTR, SIZE_T, PLARGE_INTEGER, PSIZE_T, ULONG, ULONG, ULONG);
using NtUnmapViewOfSectionFn = NTSTATUS(NTAPI*)(HANDLE, VOID*);
using NtCreateThreadExFn = NTSTATUS(NTAPI*)(
    PHANDLE, ACCESS_MASK, PVOID, HANDLE, PVOID, PVOID, ULONG, SIZE_T, SIZE_T, SIZE_T, PVOID);

template <typename T>
T NtProcedure(const char* name) noexcept {
    const auto module = GetModuleHandleW(L"ntdll.dll");
    return module != nullptr ? reinterpret_cast<T>(GetProcAddress(module, name)) : T{};
}

constexpr ULONG kSectionCommit = 0x08000000UL;
constexpr ULONG kViewUnmap = 2;
constexpr ACCESS_MASK kSectionAllAccess = 0x000F001FUL;
constexpr ULONG kThreadHideFromDebugger = 0x00000004UL;

std::size_t PageSize() noexcept {
    SYSTEM_INFO system{};
    GetNativeSystemInfo(&system);
    return system.dwPageSize == 0 ? 0x1000 : static_cast<std::size_t>(system.dwPageSize);
}

std::size_t AlignUp(std::size_t value, std::size_t alignment) noexcept {
    return alignment == 0 ? value : (value + alignment - 1) / alignment * alignment;
}

HANDLE CreateRemoteThreadHidden(
    HANDLE process, void* start, void* argument) noexcept {
    const auto create = NtProcedure<NtCreateThreadExFn>("NtCreateThreadEx");
    if (create != nullptr) {
        HANDLE thread{};
        const NTSTATUS status = create(
            &thread, THREAD_ALL_ACCESS, nullptr, process, start, argument,
            kThreadHideFromDebugger, 0, 0, 0, nullptr);
        if (status >= 0 && thread != nullptr) return thread;
        if (thread != nullptr) CloseHandle(thread);
    }
    return CreateRemoteThread(
        process, nullptr, 0, reinterpret_cast<LPTHREAD_START_ROUTINE>(start),
        argument, 0, nullptr);
}

template <typename T>
T ApiProcedure(const wchar_t* module_name, const char* name) noexcept {
    const HMODULE module = LoadLibraryW(module_name);
    return module != nullptr ? reinterpret_cast<T>(GetProcAddress(module, name)) : T{};
}

std::uint64_t SeedEntropy() noexcept {
    std::uint64_t seed{};
    using RtlGenRandomFn = BOOLEAN(NTAPI*)(PVOID, ULONG);
    const auto generator = ApiProcedure<RtlGenRandomFn>(L"advapi32.dll", "SystemFunction036");
    if (generator == nullptr ||
        generator(&seed, static_cast<ULONG>(sizeof(seed))) == FALSE) {
        LARGE_INTEGER counter{};
        QueryPerformanceCounter(&counter);
        seed = static_cast<std::uint64_t>(counter.QuadPart) ^
            (static_cast<std::uint64_t>(GetCurrentProcessId()) << 32) ^ GetTickCount64();
    }
    return seed == 0 ? 0x9e3779b97f4a7c15ULL : seed;
}

constinit std::atomic<std::uint64_t> g_random_state{0};

std::uint64_t RandomValue() noexcept {
    static_assert(std::atomic<std::uint64_t>::is_always_lock_free);
    std::uint64_t current = g_random_state.load(std::memory_order_relaxed);
    for (;;) {
        const std::uint64_t next =
            (current ? current : SeedEntropy()) * 6364136223846793005ULL + 1442695040888963407ULL;
        if (g_random_state.compare_exchange_weak(
                current, next, std::memory_order_relaxed, std::memory_order_relaxed)) {
            return next + (next >> 31);
        }
    }
}

std::size_t RandomPages(std::size_t minimum, std::size_t maximum) noexcept {
    if (maximum <= minimum) return minimum;
    const auto span = static_cast<std::uint64_t>(maximum - minimum + 1);
    return minimum + static_cast<std::size_t>(RandomValue() % span);
}

class RemoteChunk final {
public:
    RemoteChunk() = default;
    ~RemoteChunk() { Reset(); }
    RemoteChunk(const RemoteChunk&) = delete;
    RemoteChunk& operator=(const RemoteChunk&) = delete;

    [[nodiscard]] HANDLE Process() const noexcept { return process_; }
    [[nodiscard]] void* Local() const noexcept { return local_; }
    [[nodiscard]] void* Remote() const noexcept { return remote_; }
    [[nodiscard]] std::size_t Size() const noexcept { return size_; }
    [[nodiscard]] bool Valid() const noexcept {
        return local_ != nullptr && remote_ != nullptr;
    }

    [[nodiscard]] bool Create(HANDLE process, std::size_t size, DWORD& error) noexcept {
        Reset();
        if (process == nullptr || size == 0) {
            error = ERROR_INVALID_PARAMETER;
            return false;
        }
        const auto create_section = NtProcedure<NtCreateSectionFn>("NtCreateSection");
        const auto map_view = NtProcedure<NtMapViewOfSectionFn>("NtMapViewOfSection");
        if (create_section == nullptr || map_view == nullptr) {
            error = ERROR_PROC_NOT_FOUND;
            return false;
        }
        process_ = process;
        size_ = size;
        LARGE_INTEGER maximum{};
        maximum.QuadPart = static_cast<LONGLONG>(size);
        HANDLE section{};
        NTSTATUS status = create_section(
            &section, kSectionAllAccess, nullptr, &maximum,
            PAGE_EXECUTE_READWRITE, kSectionCommit, nullptr);
        if (status < 0 || section == nullptr) {
            error = status < 0 ? NtStatusToWin32(status) : ERROR_NOT_ENOUGH_MEMORY;
            return false;
        }
        section_ = section;

        void* remote{};
        SIZE_T mapped{};
        status = map_view(
            section_, process_, &remote, 0, 0, nullptr, &mapped,
            kViewUnmap, 0, PAGE_EXECUTE_READWRITE);
        if (status >= 0 && remote != nullptr) remote_ = remote;
        if (status < 0 || remote == nullptr || mapped < size) {
            error = status < 0 ? NtStatusToWin32(status) : ERROR_INVALID_ADDRESS;
            Reset();
            return false;
        }
        DWORD previous{};
        if (VirtualProtectEx(process_, remote_, size_, PAGE_NOACCESS, &previous) == FALSE) {
            error = GetLastError();
            Reset();
            return false;
        }

        void* local{};
        mapped = 0;
        status = map_view(
            section_, GetCurrentProcess(), &local, 0, 0, nullptr, &mapped,
            kViewUnmap, 0, PAGE_READWRITE);
        if (status >= 0 && local != nullptr) local_ = local;
        if (status < 0 || local == nullptr || mapped < size) {
            error = status < 0 ? NtStatusToWin32(status) : ERROR_INVALID_ADDRESS;
            Reset();
            return false;
        }
        error = ERROR_SUCCESS;
        return true;
    }

    [[nodiscard]] bool Protect(
        std::size_t offset, std::size_t length, DWORD protection) noexcept {
        if (remote_ == nullptr || offset >= size_ || length == 0 ||
            length > size_ - offset) {
            SetLastError(ERROR_INVALID_PARAMETER);
            return false;
        }
        DWORD previous{};
        return VirtualProtectEx(
            process_, static_cast<std::byte*>(remote_) + offset, length,
            protection, &previous) != FALSE;
    }

    void KeepRemote() noexcept {
        retained_ = true;
        ReleaseLocal();
    }

    void ReleaseLocal() noexcept {
        if (local_ == nullptr) return;
        const auto unmap = NtProcedure<NtUnmapViewOfSectionFn>("NtUnmapViewOfSection");
        if (unmap != nullptr) {
            static_cast<void>(unmap(GetCurrentProcess(), local_));
        } else {
            static_cast<void>(UnmapViewOfFile(local_));
        }
        local_ = nullptr;
    }

    void Reset() noexcept {
        ReleaseLocal();
        if (remote_ != nullptr && !retained_) {
            const auto unmap = NtProcedure<NtUnmapViewOfSectionFn>("NtUnmapViewOfSection");
            if (unmap != nullptr) static_cast<void>(unmap(process_, remote_));
        }
        remote_ = nullptr;
        if (section_ != nullptr) {
            CloseHandle(section_);
            section_ = nullptr;
        }
        process_ = nullptr;
        size_ = 0;
        retained_ = false;
    }

private:
    HANDLE process_{};
    HANDLE section_{};
    void* local_{};
    void* remote_{};
    std::size_t size_{};
    bool retained_{};
};

class AddressPerturbation final {
public:
    AddressPerturbation() = default;
    ~AddressPerturbation() { Release(); }
    AddressPerturbation(const AddressPerturbation&) = delete;
    AddressPerturbation& operator=(const AddressPerturbation&) = delete;

    void Bind(HANDLE process) noexcept { process_ = process; }

    void ReserveBeforeMapping() noexcept {
        if (process_ == nullptr || count_ >= blocks_.size()) return;
        const std::size_t pages = RandomPages(2, 96);
        if (void* block = VirtualAllocEx(
                process_, nullptr, pages * PageSize(),
                MEM_RESERVE, PAGE_NOACCESS);
            block != nullptr) {
            blocks_[count_++] = block;
        }
    }

    void Release() noexcept {
        for (std::size_t index = 0; index < count_; ++index) {
            if (blocks_[index] != nullptr) {
                static_cast<void>(VirtualFreeEx(process_, blocks_[index], 0, MEM_RELEASE));
                blocks_[index] = nullptr;
            }
        }
        count_ = 0;
    }

private:
    HANDLE process_{};
    std::array<void*, 8> blocks_{};
    std::size_t count_{};
};

constexpr std::uint32_t kAttachRecordVersion = 0x43424131u;

struct AttachRecord final {
    std::uint32_t version;
    std::uint32_t process_id;
    std::uint64_t creation_time;
    std::uint64_t image_base;
};

static_assert(sizeof(AttachRecord) == 24);

std::filesystem::path AttachRecordPath(const std::filesystem::path& runtime_root) {
    return runtime_root / L"state" / L"" ABC_BRAND_LOWER L"-attach.state";
}

bool QueryCreationTime(HANDLE process, std::uint64_t& value) noexcept {
    FILETIME created{};
    FILETIME exited{};
    FILETIME kernel{};
    FILETIME user{};
    if (GetProcessTimes(process, &created, &exited, &kernel, &user) == FALSE) return false;
    value = (static_cast<std::uint64_t>(created.dwHighDateTime) << 32) | created.dwLowDateTime;
    return true;
}

bool ReadAttachRecord(
    const std::filesystem::path& path, AttachRecord& record) noexcept {
    try {
        std::ifstream input(path, std::ios::binary);
        if (!input) return false;
        AttachRecord loaded{};
        input.read(reinterpret_cast<char*>(&loaded), sizeof(loaded));
        if (!input) return false;
        record = loaded;
        return true;
    } catch (...) {
        return false;
    }
}

bool WriteAttachRecord(
    const std::filesystem::path& path, const AttachRecord& record) noexcept {
    try {
        std::error_code error;
        std::filesystem::create_directories(path.parent_path(), error);
        if (error) return false;
        const auto temporary = path.parent_path() / L"" ABC_BRAND_LOWER L"-attach.pending";
        {
            std::ofstream output(temporary, std::ios::binary | std::ios::trunc);
            output.write(
                reinterpret_cast<const char*>(&record), static_cast<std::streamsize>(sizeof(record)));
            output.flush();
            if (!output) return false;
        }
        if (MoveFileExW(
                temporary.c_str(), path.c_str(),
                MOVEFILE_REPLACE_EXISTING | MOVEFILE_WRITE_THROUGH) == FALSE) {
            std::filesystem::remove(temporary, error);
            return false;
        }
        return true;
    } catch (...) {
        return false;
    }
}

struct RemoteMappingLayout final {
    std::size_t page_size{};
    std::size_t image_size{};
    std::size_t header_span{};
};

std::optional<RemoteMappingLayout> BuildMappingLayout(
    const IMAGE_NT_HEADERS64& headers) noexcept {
    const std::size_t page = PageSize();
    const std::size_t image_size = AlignUp(headers.OptionalHeader.SizeOfImage, page);
    if (page == 0 || image_size < headers.OptionalHeader.SizeOfImage || image_size == 0) {
        return std::nullopt;
    }
    std::size_t header_span = headers.OptionalHeader.SizeOfHeaders;
    const auto* sections = IMAGE_FIRST_SECTION(&headers);
    for (WORD index = 0; index < headers.FileHeader.NumberOfSections; ++index) {
        if (header_span > sections[index].VirtualAddress) {
            header_span = sections[index].VirtualAddress;
        }
    }
    if (header_span > image_size) header_span = image_size;
    return RemoteMappingLayout{page, image_size, header_span};
}

#include "manual_map_common_capture.inc"

#include "manual_map_common_pe_image.inc"

bool IsApiSetModuleName(std::wstring_view name) {
    const std::wstring folded = Fold(std::wstring(name));
    return folded.starts_with(L"api-ms-") || folded.starts_with(L"ext-ms-");
}

LocalModule LoadLocalDependency(
    const std::filesystem::path& image_directory, std::wstring_view name) {
    // ApiSet virtual DLLs (api-ms-*, ext-ms-*) must be loaded by bare name so
    // the Windows loader redirects them via ApiSetSchema to the real host DLL.
    // Passing a full path bypasses ApiSet redirection and can load physical
    // downlevel stub DLLs in System32 that forward back to the caller DLL.
    if (IsApiSetModuleName(name)) {
        return LocalModule(LoadLibraryExW(
            std::wstring(name).c_str(), nullptr, LOAD_LIBRARY_SEARCH_SYSTEM32));
    }
    const auto adjacent = image_directory / std::filesystem::path(name);
    std::error_code error;
    HMODULE module{};
    if (std::filesystem::is_regular_file(adjacent, error) && !error) {
        module = LoadLibraryExW(
            adjacent.c_str(), nullptr,
            LOAD_LIBRARY_SEARCH_DLL_LOAD_DIR | LOAD_LIBRARY_SEARCH_DEFAULT_DIRS);
    } else {
        std::wstring system_directory(32768, L'\0');
        const UINT length = GetSystemDirectoryW(
            system_directory.data(), static_cast<UINT>(system_directory.size()));
        if (length != 0 && length < system_directory.size()) {
            system_directory.resize(length);
            const auto system_path =
                std::filesystem::path(system_directory) / std::filesystem::path(name);
            if (std::filesystem::is_regular_file(system_path, error) && !error) {
                module = LoadLibraryExW(
                    system_path.c_str(), nullptr, LOAD_LIBRARY_SEARCH_SYSTEM32);
            }
        }
        if (module == nullptr) {
            module = LoadLibraryExW(
                std::wstring(name).c_str(), nullptr, LOAD_LIBRARY_SEARCH_SYSTEM32);
        }
        if (module == nullptr) {
            module = LoadLibraryExW(
                std::wstring(name).c_str(), nullptr, LOAD_LIBRARY_SEARCH_DEFAULT_DIRS);
        }
    }
    return LocalModule(module);
}

#include "manual_map_common_module_address.inc"

template <typename T>
const T* LoadedImageRva(
    const std::byte* base, std::size_t image_size, DWORD rva, std::size_t count = 1) noexcept {
    if (base == nullptr || rva == 0 || count == 0 ||
        count > (std::numeric_limits<std::size_t>::max)() / sizeof(T)) {
        return nullptr;
    }
    const std::size_t bytes = count * sizeof(T);
    if (static_cast<std::size_t>(rva) > image_size ||
        bytes > image_size - static_cast<std::size_t>(rva)) {
        return nullptr;
    }
    return reinterpret_cast<const T*>(base + rva);
}

// Reads the DLL's own PE export table rather than calling GetProcAddress so that
// Windows AppCompat shims attached to the launcher process (e.g. apphelp.dll
// InsHook_*/MbHook_* wrappers) are never copied into the target process where
// the shim engine is uninitialized.
FARPROC ResolveLocalExportDirect(
    HMODULE module, const char* symbol_name, std::optional<WORD> symbol_ordinal,
    const std::filesystem::path& image_directory,
    std::vector<LocalModule>& retained_modules, std::size_t depth = 0) {
    constexpr std::size_t kMaxForwardDepth = 16;
    if (module == nullptr || depth >= kMaxForwardDepth) return nullptr;

    const auto* base = reinterpret_cast<const std::byte*>(module);
    const auto* dos = reinterpret_cast<const IMAGE_DOS_HEADER*>(base);
    if (dos->e_magic != IMAGE_DOS_SIGNATURE || dos->e_lfanew < sizeof(IMAGE_DOS_HEADER) ||
        dos->e_lfanew > 0x100000) {
        return nullptr;
    }
    const auto* headers = reinterpret_cast<const IMAGE_NT_HEADERS64*>(base + dos->e_lfanew);
    if (headers->Signature != IMAGE_NT_SIGNATURE ||
        headers->OptionalHeader.Magic != IMAGE_NT_OPTIONAL_HDR64_MAGIC) {
        return nullptr;
    }
    const std::size_t image_size = headers->OptionalHeader.SizeOfImage;
    const auto& data = headers->OptionalHeader.DataDirectory[IMAGE_DIRECTORY_ENTRY_EXPORT];
    if (data.VirtualAddress == 0 || data.Size < sizeof(IMAGE_EXPORT_DIRECTORY) ||
        static_cast<std::size_t>(data.VirtualAddress) > image_size ||
        data.Size > image_size - data.VirtualAddress) {
        return nullptr;
    }
    const auto* exports = LoadedImageRva<IMAGE_EXPORT_DIRECTORY>(
        base, image_size, data.VirtualAddress);
    if (exports == nullptr || exports->NumberOfFunctions == 0) return nullptr;
    const auto* functions = LoadedImageRva<DWORD>(
        base, image_size, exports->AddressOfFunctions, exports->NumberOfFunctions);
    if (functions == nullptr) return nullptr;

    DWORD rva{};
    if (symbol_ordinal.has_value()) {
        if (*symbol_ordinal < exports->Base) return nullptr;
        const DWORD index = *symbol_ordinal - exports->Base;
        if (index >= exports->NumberOfFunctions) return nullptr;
        rva = functions[index];
    } else {
        if (symbol_name == nullptr || *symbol_name == '\0' || exports->NumberOfNames == 0) {
            return nullptr;
        }
        const auto* names = LoadedImageRva<DWORD>(
            base, image_size, exports->AddressOfNames, exports->NumberOfNames);
        const auto* ordinals = LoadedImageRva<WORD>(
            base, image_size, exports->AddressOfNameOrdinals, exports->NumberOfNames);
        if (names == nullptr || ordinals == nullptr) return nullptr;
        bool found{};
        for (DWORD index = 0; index < exports->NumberOfNames; ++index) {
            const char* candidate = LoadedImageRva<char>(base, image_size, names[index]);
            if (candidate == nullptr ||
                std::memchr(candidate, '\0', image_size - names[index]) == nullptr) {
                return nullptr;
            }
            if (std::strcmp(candidate, symbol_name) == 0) {
                const WORD ordinal_index = ordinals[index];
                if (ordinal_index >= exports->NumberOfFunctions) return nullptr;
                rva = functions[ordinal_index];
                found = true;
                break;
            }
        }
        if (!found) return nullptr;
    }
    if (rva == 0 || static_cast<std::size_t>(rva) >= image_size) return nullptr;

    const bool forwarded =
        rva >= data.VirtualAddress && rva < data.VirtualAddress + data.Size;
    if (!forwarded) {
        return reinterpret_cast<FARPROC>(const_cast<std::byte*>(base + rva));
    }

    const char* forwarder_ptr = LoadedImageRva<char>(base, image_size, rva);
    const std::size_t forwarder_limit = data.VirtualAddress + data.Size - rva;
    if (forwarder_ptr == nullptr ||
        std::memchr(forwarder_ptr, '\0', forwarder_limit) == nullptr) {
        return nullptr;
    }
    const std::string_view forwarder(forwarder_ptr);
    const std::size_t dot = forwarder.rfind('.');
    if (dot == std::string_view::npos || dot == 0 || dot + 1 >= forwarder.size()) {
        return nullptr;
    }
    std::string dll_name(forwarder.substr(0, dot));
    if (dll_name.find('.') == std::string::npos) dll_name += ".dll";
    const std::wstring wide_dll(dll_name.begin(), dll_name.end());
    LocalModule target = LoadLocalDependency(image_directory, wide_dll);
    if (target.Get() == nullptr || target.Get() == module) return nullptr;
    HMODULE target_handle = target.Get();
    retained_modules.push_back(std::move(target));

    const std::string_view target_symbol = forwarder.substr(dot + 1);
    if (!target_symbol.empty() && target_symbol.front() == '#') {
        if (target_symbol.size() == 1) return nullptr;
        std::uint32_t parsed{};
        for (std::size_t i = 1; i < target_symbol.size(); ++i) {
            if (target_symbol[i] < '0' || target_symbol[i] > '9') return nullptr;
            parsed = parsed * 10U + static_cast<std::uint32_t>(target_symbol[i] - '0');
            if (parsed > 0xffffU) return nullptr;
        }
        return ResolveLocalExportDirect(
            target_handle, nullptr, static_cast<WORD>(parsed),
            image_directory, retained_modules, depth + 1);
    }
    const std::string target_name(target_symbol);
    return ResolveLocalExportDirect(
        target_handle, target_name.c_str(), std::nullopt,
        image_directory, retained_modules, depth + 1);
}

bool RemoteLoadLibrary(
    HANDLE process, const std::filesystem::path& path,
    RemoteModuleMap& modules, std::string& failure, DWORD& loader_result,
    DWORD& win32_error, bool compatibility_mode) {
    std::vector<LocalModule> retained;
    const FARPROC local_load_library = ResolveLocalExportDirect(
        GetModuleHandleW(L"kernel32.dll"), "LoadLibraryW", std::nullopt, {}, retained);
    const auto remote_load_library =
        RemoteAddressForLocalProcedure(local_load_library, modules);
    if (!remote_load_library) {
        win32_error = ERROR_PROC_NOT_FOUND;
        failure = "remote LoadLibraryW address could not be resolved";
        return false;
    }
    const std::wstring value = path.wstring();
    const std::size_t bytes = (value.size() + 1) * sizeof(wchar_t);
    RemoteAllocation argument(
        process, VirtualAllocEx(process, nullptr, bytes, MEM_COMMIT | MEM_RESERVE, PAGE_READWRITE),
        bytes);
    if (argument.address == nullptr || WriteProcessMemory(
            process, argument.address, value.c_str(), bytes, nullptr) == FALSE) {
        win32_error = GetLastError();
        failure = "remote dependency path could not be written";
        return false;
    }
    Handle thread;
    if (compatibility_mode) {
        thread.Reset(CreateRemoteThread(
            process, nullptr, 0,
            reinterpret_cast<LPTHREAD_START_ROUTINE>(*remote_load_library),
            argument.address, 0, nullptr));
    } else {
        thread.Reset(CreateRemoteThreadHidden(
            process, reinterpret_cast<void*>(*remote_load_library), argument.address));
    }
    if (!thread) {
        win32_error = GetLastError();
        failure = "remote dependency loader thread could not be created";
        return false;
    }
    const DWORD wait = WaitForSingleObject(thread.Get(), 15000);
    if (wait != WAIT_OBJECT_0) {
        argument.retained = true;
        win32_error = wait == WAIT_FAILED ? GetLastError() : ERROR_TIMEOUT;
        failure = "remote dependency loader did not complete";
        return false;
    }
    // The thread's exit code is LoadLibraryW's result in the target: zero means the target's
    // loader refused the module, which is a different fault from "loaded but not enumerable".
    // GetExitCodeThread only carries a DWORD, so a non-zero value identifies "accepted" without
    // reproducing the 64-bit HMODULE; the module snapshot below stays authoritative.
    static_cast<void>(GetExitCodeThread(thread.Get(), &loader_result));
    DWORD snapshot_error{};
    modules = SnapshotModules(process, snapshot_error);
    if (snapshot_error != ERROR_SUCCESS) {
        win32_error = snapshot_error;
        failure = "remote modules could not be refreshed";
        return false;
    }
    return true;
}

bool EnsureRemoteModule(
    HANDLE process, const std::filesystem::path& requested,
    RemoteModuleMap& modules, std::string& failure, DWORD& win32_error,
    bool compatibility_mode) {
    const std::wstring name = Fold(requested.filename().wstring());
    if (FindRemoteModule(modules, requested) != modules.end()) return true;
    DWORD loader_result{};
    if (!RemoteLoadLibrary(
            process, requested, modules, failure, loader_result, win32_error,
            compatibility_mode)) {
        return false;
    }
    if (FindRemoteModule(modules, requested) != modules.end()) return true;
    const bool api_set = name.starts_with(L"api-ms-") || name.starts_with(L"ext-ms-");
    if (api_set) return true;
    char result_text[32]{};
    std::snprintf(result_text, sizeof(result_text), "0x%lx",
        static_cast<unsigned long>(loader_result));
    win32_error = ERROR_MOD_NOT_FOUND;
    failure = "remote dependency was not visible after loading: " +
        WideUtf8(name) + " (remote loader thread exit code " + result_text + ")";
    return false;
}

bool ResolveOneImport(
    HANDLE process, HMODULE local_module, std::string_view module_name,
    const std::filesystem::path& image_directory,
    const IMAGE_THUNK_DATA64& source, IMAGE_THUNK_DATA64& destination,
    RemoteModuleMap& modules, std::string& failure, DWORD& win32_error,
    const std::vector<std::byte>& image, ImportOverride* import_override,
    bool compatibility_mode) {
    std::vector<LocalModule> retained_forwarders;
    std::string symbol_label;
    FARPROC procedure{};
    if (IMAGE_SNAP_BY_ORDINAL64(source.u1.Ordinal)) {
        const auto ordinal = static_cast<WORD>(IMAGE_ORDINAL64(source.u1.Ordinal));
        symbol_label = "#" + std::to_string(ordinal);
        procedure = ResolveLocalExportDirect(
            local_module, nullptr, ordinal,
            image_directory, retained_forwarders);
    } else {
        const auto* import = Rva<IMAGE_IMPORT_BY_NAME>(
            image, static_cast<std::uint32_t>(source.u1.AddressOfData));
        if (import == nullptr) {
            win32_error = ERROR_BAD_EXE_FORMAT;
            failure = "import name is outside the core image";
            return false;
        }
        const std::size_t name_offset = static_cast<std::size_t>(
            reinterpret_cast<const std::byte*>(import->Name) - image.data());
        if (name_offset >= image.size() ||
            std::memchr(import->Name, '\0', image.size() - name_offset) == nullptr) {
            win32_error = ERROR_BAD_EXE_FORMAT;
            failure = "import name is not terminated";
            return false;
        }
        if (import_override != nullptr && import_override->name == import->Name) {
            destination.u1.Function = import_override->address;
            import_override->applied = true;
            return true;
        }
        symbol_label = reinterpret_cast<const char*>(import->Name);
        procedure = ResolveLocalExportDirect(
            local_module, reinterpret_cast<const char*>(import->Name), std::nullopt,
            image_directory, retained_forwarders);
    }
    const auto owner = OwningModule(procedure);
    if (!owner) {
        win32_error = ERROR_PROC_NOT_FOUND;
        failure = "imported procedure could not be resolved: " +
            std::string(module_name) + "!" + symbol_label;
        return false;
    }
    if (!EnsureRemoteModule(
            process, owner->second, modules, failure, win32_error, compatibility_mode)) {
        return false;
    }
    const auto remote = RemoteAddressForLocalProcedure(procedure, modules);
    if (!remote) {
        win32_error = ERROR_PROC_NOT_FOUND;
        failure = "remote imported procedure address could not be resolved: " +
            std::string(module_name) + "!" + symbol_label;
        return false;
    }
    destination.u1.Function = *remote;
    return true;
}

bool ResolveThunkTable(
    HANDLE process, std::vector<std::byte>& image, HMODULE local_module,
    std::string_view module_name, const std::filesystem::path& image_directory,
    DWORD source_rva, DWORD destination_rva,
    RemoteModuleMap& modules, std::string& failure, DWORD& win32_error,
    ImportOverride* import_override, bool compatibility_mode) {
    const std::size_t maximum = image.size() / sizeof(IMAGE_THUNK_DATA64);
    for (std::size_t index = 0; index < maximum; ++index) {
        auto* source = Rva<IMAGE_THUNK_DATA64>(
            image, source_rva + static_cast<DWORD>(index * sizeof(IMAGE_THUNK_DATA64)));
        auto* destination = Rva<IMAGE_THUNK_DATA64>(
            image, destination_rva + static_cast<DWORD>(index * sizeof(IMAGE_THUNK_DATA64)));
        if (source == nullptr || destination == nullptr) {
            win32_error = ERROR_BAD_EXE_FORMAT;
            failure = "import thunk table is outside the core image";
            return false;
        }
        if (source->u1.AddressOfData == 0) return true;
        const IMAGE_THUNK_DATA64 source_value = *source;
        if (!ResolveOneImport(
                process, local_module, module_name, image_directory, source_value, *destination,
                modules, failure, win32_error, image, import_override, compatibility_mode)) {
            return false;
        }
    }
    win32_error = ERROR_BAD_EXE_FORMAT;
    failure = "import thunk table is not terminated";
    return false;
}

void PreloadTargetAdjacentModule(
    HANDLE process,
    const std::filesystem::path& target_directory,
    const std::filesystem::path& image_directory,
    const std::wstring& wide_name,
    RemoteModuleMap& modules,
    bool compatibility_mode) noexcept {
    if (target_directory.empty() || IsApiSetModuleName(wide_name)) return;
    std::error_code error;
    const auto image_adjacent = image_directory / wide_name;
    if (std::filesystem::is_regular_file(image_adjacent, error) && !error) return;
    error.clear();
    const auto target_adjacent = target_directory / wide_name;
    if (!std::filesystem::is_regular_file(target_adjacent, error) || error) return;
    if (modules.find(Fold(wide_name)) != modules.end()) return;
    // Load the game-adjacent proxy/override DLL (e.g. winhttp.dll, dxgi.dll) into
    // the target process before resolving the same bare module name from System32.
    // Otherwise RemoteLoadLibrary(System32\...) registers System32\<dll> under
    // that bare name first in the PEB and stops the game from loading its proxy.
    DWORD loader_result{};
    DWORD win32_error{};
    std::string failure;
    static_cast<void>(RemoteLoadLibrary(
        process, std::filesystem::absolute(target_adjacent), modules,
        failure, loader_result, win32_error, compatibility_mode));
}

bool ResolveImports(
    HANDLE process, ParsedImage& parsed,
    RemoteModuleMap& modules, std::string& failure, DWORD& win32_error,
    ImportOverride* import_override = nullptr, bool compatibility_mode = false,
    const std::filesystem::path& target_directory = {}) {
    win32_error = ERROR_SUCCESS;
    auto* headers = Headers(parsed.mapped);
    if (headers == nullptr) {
        win32_error = ERROR_BAD_EXE_FORMAT;
        return false;
    }
    const auto image_directory = parsed.source_path.parent_path();
    const auto& directory = headers->OptionalHeader.DataDirectory[IMAGE_DIRECTORY_ENTRY_IMPORT];
    if (directory.VirtualAddress != 0) {
        const std::size_t maximum = directory.Size / sizeof(IMAGE_IMPORT_DESCRIPTOR);
        bool terminated{};
        for (std::size_t index = 0; index < maximum; ++index) {
            auto* descriptor = Rva<IMAGE_IMPORT_DESCRIPTOR>(
                parsed.mapped,
                directory.VirtualAddress + static_cast<DWORD>(
                    index * sizeof(IMAGE_IMPORT_DESCRIPTOR)));
            if (descriptor == nullptr) {
                win32_error = ERROR_BAD_EXE_FORMAT;
                failure = "import directory is outside the core image";
                return false;
            }
            if (descriptor->Name == 0) {
                terminated = true;
                break;
            }
            const char* name = Rva<char>(parsed.mapped, descriptor->Name);
            if (name == nullptr || std::memchr(
                    name, '\0', parsed.mapped.size() - descriptor->Name) == nullptr) {
                win32_error = ERROR_BAD_EXE_FORMAT;
                failure = "import module name is invalid";
                return false;
            }
            const std::wstring wide_name(name, name + std::strlen(name));
            const auto adjacent = image_directory / wide_name;
            std::error_code error;
            LocalModule local = LoadLocalDependency(image_directory, wide_name);
            if (local.Get() == nullptr) {
                const DWORD load_error = GetLastError();
                win32_error = load_error != ERROR_SUCCESS ? load_error : ERROR_MOD_NOT_FOUND;
                failure = "local dependency could not be loaded for import resolution: " +
                    std::string(name);
                return false;
            }
            const auto remote_request =
                !IsApiSetModuleName(wide_name) &&
                std::filesystem::is_regular_file(adjacent, error) && !error
                ? std::filesystem::absolute(adjacent) : LocalModulePath(local.Get());
            if (remote_request.empty()) {
                win32_error = ERROR_MOD_NOT_FOUND;
                failure = "local dependency path could not be resolved: " + std::string(name);
                return false;
            }
            PreloadTargetAdjacentModule(
                process, target_directory, image_directory, wide_name, modules, compatibility_mode);
            if (!EnsureRemoteModule(
                    process, remote_request, modules, failure, win32_error, compatibility_mode)) {
                return false;
            }
            const DWORD source = descriptor->OriginalFirstThunk != 0
                ? descriptor->OriginalFirstThunk : descriptor->FirstThunk;
            if (!ResolveThunkTable(
                    process, parsed.mapped, local.Get(), name, image_directory,
                    source, descriptor->FirstThunk, modules, failure, win32_error,
                    import_override, compatibility_mode)) {
                return false;
            }
        }
        if (!terminated) {
            win32_error = ERROR_BAD_EXE_FORMAT;
            failure = "import directory is not terminated";
            return false;
        }
    }

    const auto& delay =
        headers->OptionalHeader.DataDirectory[IMAGE_DIRECTORY_ENTRY_DELAY_IMPORT];
    if (delay.VirtualAddress == 0) return true;
    const std::size_t maximum = delay.Size / sizeof(DelayImportDescriptor);
    bool terminated{};
    for (std::size_t index = 0; index < maximum; ++index) {
        auto* descriptor = Rva<DelayImportDescriptor>(
            parsed.mapped,
            delay.VirtualAddress + static_cast<DWORD>(
                index * sizeof(DelayImportDescriptor)));
        if (descriptor == nullptr) {
            win32_error = ERROR_BAD_EXE_FORMAT;
            failure = "delay import directory is outside the core image";
            return false;
        }
        if (descriptor->name == 0) {
            terminated = true;
            break;
        }
        if ((descriptor->attributes & 1U) == 0) {
            win32_error = ERROR_BAD_EXE_FORMAT;
            failure = "VA-based delay imports are not supported for x64 images";
            return false;
        }
        const char* name = Rva<char>(parsed.mapped, descriptor->name);
        if (name == nullptr || std::memchr(
                name, '\0', parsed.mapped.size() - descriptor->name) == nullptr) {
            win32_error = ERROR_BAD_EXE_FORMAT;
            failure = "delay import module name is invalid";
            return false;
        }
        const std::wstring wide_name(name, name + std::strlen(name));
        const auto adjacent = image_directory / wide_name;
        std::error_code error;
        LocalModule local = LoadLocalDependency(image_directory, wide_name);
        if (local.Get() == nullptr) {
            const DWORD load_error = GetLastError();
            win32_error = load_error != ERROR_SUCCESS ? load_error : ERROR_MOD_NOT_FOUND;
            failure = "delay import dependency could not be loaded: " + std::string(name);
            return false;
        }
        const auto remote_request =
            !IsApiSetModuleName(wide_name) &&
            std::filesystem::is_regular_file(adjacent, error) && !error
            ? std::filesystem::absolute(adjacent) : LocalModulePath(local.Get());
        if (remote_request.empty()) {
            win32_error = ERROR_MOD_NOT_FOUND;
            failure = "delay import dependency path could not be resolved: " + std::string(name);
            return false;
        }
        PreloadTargetAdjacentModule(
            process, target_directory, image_directory, wide_name, modules, compatibility_mode);
        if (!EnsureRemoteModule(
                process, remote_request, modules, failure, win32_error, compatibility_mode) ||
            !ResolveThunkTable(
                process, parsed.mapped, local.Get(), name, image_directory,
                descriptor->import_name_table, descriptor->import_address_table,
                modules, failure, win32_error, import_override, compatibility_mode)) {
            if (win32_error == ERROR_SUCCESS) win32_error = ERROR_MOD_NOT_FOUND;
            if (failure.empty()) failure = "delay import dependency could not be resolved";
            return false;
        }
    }
    if (!terminated) {
        win32_error = ERROR_BAD_EXE_FORMAT;
        failure = "delay import directory is not terminated";
        return false;
    }
    return true;
}

#include "manual_map_common_pe_export.inc"

[[maybe_unused]] RemoteAllocation WriteRemoteWideString(HANDLE process, const std::filesystem::path& path) {
    const std::wstring value = path.wstring();
    const std::size_t bytes = (value.size() + 1) * sizeof(wchar_t);
    RemoteAllocation result(
        process, VirtualAllocEx(process, nullptr, bytes, MEM_COMMIT | MEM_RESERVE, PAGE_READWRITE),
        bytes);
    if (result.address == nullptr || WriteProcessMemory(
            process, result.address, value.c_str(), bytes, nullptr) == FALSE) {
        result = {};
    }
    return result;
}

bool ProtectMappedImage(
    RemoteChunk& chunk, const RemoteMappingLayout& layout,
    std::vector<std::byte>& image) {
    auto* headers = Headers(image);
    if (headers == nullptr) return false;
    const std::size_t header_pages = (std::min)(
        AlignUp(layout.header_span, layout.page_size), layout.image_size);
    if (header_pages != 0 && !chunk.Protect(0, header_pages, PAGE_READONLY)) return false;
    const auto* sections = IMAGE_FIRST_SECTION(headers);
    for (WORD index = 0; index < headers->FileHeader.NumberOfSections; ++index) {
        const auto& section = sections[index];
        const std::size_t size = (std::max)(
            static_cast<std::size_t>(section.Misc.VirtualSize),
            static_cast<std::size_t>(section.SizeOfRawData));
        if (size == 0) continue;
        if (!chunk.Protect(
                section.VirtualAddress, size, SectionProtection(section.Characteristics))) {
            return false;
        }
    }
    return FlushInstructionCache(chunk.Process(), chunk.Remote(), layout.image_size) != FALSE;
}

bool ScrubMappedImage(
    const RemoteChunk& chunk, const RemoteMappingLayout& layout,
    const std::vector<std::byte>& image) {
    auto* const local = static_cast<std::byte*>(chunk.Local());
    if (local == nullptr) return false;
    const auto* headers = Headers(image);
    if (headers == nullptr) return false;

    const auto& exports = headers->OptionalHeader.DataDirectory[IMAGE_DIRECTORY_ENTRY_EXPORT];
    std::uint32_t export_rva{};
    std::uint32_t export_size{};
    if (exports.VirtualAddress != 0 && exports.Size != 0 &&
        exports.VirtualAddress < layout.image_size) {
        export_rva = exports.VirtualAddress;
        export_size = static_cast<std::uint32_t>(
            (std::min)(static_cast<std::size_t>(exports.Size),
                       layout.image_size - exports.VirtualAddress));
    }

    const std::size_t header_bytes = (std::min)(layout.header_span, layout.image_size);
    if (header_bytes != 0) std::memset(local, 0, header_bytes);
    if (export_size != 0) std::memset(local + export_rva, 0, export_size);
    return true;
}

bool ReadRemote(HANDLE process, std::uintptr_t address, void* output, std::size_t size) {
    SIZE_T read{};
    return ReadProcessMemory(
        process, reinterpret_cast<const void*>(address), output, size, &read) != FALSE &&
        read == size;
}

bool RemoteImageExportsCoreStart(
    HANDLE process, std::uintptr_t base, std::size_t region_size) {
    IMAGE_DOS_HEADER dos{};
    if (region_size < sizeof(IMAGE_DOS_HEADER) ||
        !ReadRemote(process, base, &dos, sizeof(dos)) ||
        dos.e_magic != IMAGE_DOS_SIGNATURE || dos.e_lfanew < 0 ||
        region_size < sizeof(IMAGE_NT_HEADERS64) ||
        static_cast<std::size_t>(dos.e_lfanew) > region_size - sizeof(IMAGE_NT_HEADERS64)) {
        return false;
    }
    IMAGE_NT_HEADERS64 headers{};
    if (!ReadRemote(process, base + dos.e_lfanew, &headers, sizeof(headers)) ||
        headers.Signature != IMAGE_NT_SIGNATURE ||
        headers.FileHeader.Machine != IMAGE_FILE_MACHINE_AMD64 ||
        (headers.FileHeader.Characteristics & IMAGE_FILE_DLL) == 0 ||
        headers.OptionalHeader.SizeOfImage < headers.OptionalHeader.SizeOfHeaders) {
        return false;
    }
    const auto& data = headers.OptionalHeader.DataDirectory[IMAGE_DIRECTORY_ENTRY_EXPORT];
    if (data.VirtualAddress == 0 || data.Size < sizeof(IMAGE_EXPORT_DIRECTORY) ||
        data.VirtualAddress > headers.OptionalHeader.SizeOfImage - sizeof(IMAGE_EXPORT_DIRECTORY)) {
        return false;
    }
    IMAGE_EXPORT_DIRECTORY exports{};
    if (!ReadRemote(process, base + data.VirtualAddress, &exports, sizeof(exports)) ||
        exports.NumberOfNames == 0 || exports.NumberOfNames > 65536) {
        return false;
    }
    std::vector<DWORD> names(exports.NumberOfNames);
    if (!ReadRemote(
            process, base + exports.AddressOfNames, names.data(),
            names.size() * sizeof(DWORD))) {
        return false;
    }
    for (DWORD rva : names) {
        std::array<char, 64> name{};
        SIZE_T read{};
        if (ReadProcessMemory(
                process, reinterpret_cast<const void*>(base + rva), name.data(),
                name.size() - 1, &read) != FALSE && read != 0 &&
            std::string_view(name.data()) == abi::kCoreStartEntry) {
            return true;
        }
    }
    return false;
}

bool HasMappedCore(
    HANDLE process, const std::filesystem::path& state_path) {
    AttachRecord record{};
    std::uint64_t creation_time{};
    if (ReadAttachRecord(state_path, record) &&
        record.version == kAttachRecordVersion &&
        QueryCreationTime(process, creation_time) &&
        record.creation_time == creation_time &&
        record.process_id == GetProcessId(process)) {
        return true;
    }
    SYSTEM_INFO system{};
    GetNativeSystemInfo(&system);
    std::uintptr_t address = reinterpret_cast<std::uintptr_t>(system.lpMinimumApplicationAddress);
    const auto maximum = reinterpret_cast<std::uintptr_t>(system.lpMaximumApplicationAddress);
    std::uintptr_t inspected_allocation{};
    while (address < maximum) {
        MEMORY_BASIC_INFORMATION region{};
        if (VirtualQueryEx(
                process, reinterpret_cast<const void*>(address), &region, sizeof(region)) == 0) {
            break;
        }
        const auto base = reinterpret_cast<std::uintptr_t>(region.AllocationBase);
        const bool fresh_allocation = base != 0 && base != inspected_allocation;
        if (region.State == MEM_COMMIT && fresh_allocation &&
            region.Protect != PAGE_NOACCESS &&
            RemoteImageExportsCoreStart(process, base, region.RegionSize)) {
            return true;
        }
        inspected_allocation = base;
        const auto next = reinterpret_cast<std::uintptr_t>(region.BaseAddress) + region.RegionSize;
        if (next <= address) break;
        address = next;
    }
    return false;
}

bool IsCurrentProcessElevated() noexcept {
    HANDLE raw_token{};
    if (OpenProcessToken(GetCurrentProcess(), TOKEN_QUERY, &raw_token) == FALSE) {
        return false;
    }
    Handle token(raw_token);
    TOKEN_ELEVATION elevation{};
    DWORD size{};
    return GetTokenInformation(
               token.Get(), TokenElevation, &elevation, sizeof(elevation), &size) != FALSE &&
        elevation.TokenIsElevated != 0;
}

// The official launcher keeps the game's shader cache off non-ASCII profile
// paths.  Direct launches need the same TEMP/TMP override for the game only.
bool HasNonAscii(std::wstring_view text) noexcept {
    for (const wchar_t character : text) {
        if (static_cast<std::uint32_t>(character) > 0x7f) return true;
    }
    return false;
}

std::wstring EnvironmentValue(const wchar_t* name) {
    const DWORD required = GetEnvironmentVariableW(name, nullptr, 0);
    if (required == 0) return {};
    std::wstring value(required, L'\0');
    const DWORD length = GetEnvironmentVariableW(name, value.data(), required);
    if (length == 0 || length >= required) return {};
    value.resize(length);
    return value;
}

std::wstring_view EnvironmentName(const std::wstring_view entry) noexcept {
    const std::size_t separator = entry.find(L'=', entry.starts_with(L'=') ? 1 : 0);
    return separator == std::wstring_view::npos ? entry : entry.substr(0, separator);
}

bool BuildLaunchEnvironment(
    const std::filesystem::path& temp_directory,
    std::vector<wchar_t>& block, DWORD& error) noexcept {
    block.clear();
    error = ERROR_SUCCESS;
    struct EnvironmentStrings final {
        EnvironmentStrings() : value(GetEnvironmentStringsW()) {}
        ~EnvironmentStrings() {
            if (value != nullptr) FreeEnvironmentStringsW(value);
        }
        EnvironmentStrings(const EnvironmentStrings&) = delete;
        EnvironmentStrings& operator=(const EnvironmentStrings&) = delete;
        LPWCH value;
    } source;
    if (source.value == nullptr) {
        error = GetLastError();
        return false;
    }

    std::vector<std::wstring> entries;
    try {
        for (const wchar_t* cursor = source.value; *cursor != L'\0';) {
            std::wstring entry(cursor);
            cursor += entry.size() + 1;
            const std::wstring name = Fold(std::wstring(EnvironmentName(entry)));
            if (name == L"temp" || name == L"tmp") continue;
            entries.push_back(std::move(entry));
        }

        const std::wstring value = temp_directory.wstring();
        entries.push_back(L"TEMP=" + value);
        entries.push_back(L"TMP=" + value);
        std::sort(entries.begin(), entries.end(),
            [](const std::wstring& left, const std::wstring& right) {
                const std::wstring_view left_name = EnvironmentName(left);
                const std::wstring_view right_name = EnvironmentName(right);
                const int order = CompareStringOrdinal(
                    left_name.data(), static_cast<int>(left_name.size()),
                    right_name.data(), static_cast<int>(right_name.size()), TRUE);
                if (order == CSTR_LESS_THAN) return true;
                if (order == CSTR_GREATER_THAN) return false;
                return CompareStringOrdinal(
                           left.c_str(), -1, right.c_str(), -1, TRUE) == CSTR_LESS_THAN;
            });

        std::size_t characters{};
        for (const auto& entry : entries) characters += entry.size() + 1;
        block.reserve(characters + 1);
        for (const auto& entry : entries) {
            block.insert(block.end(), entry.begin(), entry.end());
            block.push_back(L'\0');
        }
        block.push_back(L'\0');
        return true;
    } catch (...) {
        block.clear();
        error = ERROR_NOT_ENOUGH_MEMORY;
        return false;
    }
}

// Prefer the official launcher's location, then fall back to shared ASCII
// directories when the current token cannot create or write the preferred one.
std::vector<std::filesystem::path> LaunchTempCandidates() {
    std::vector<std::filesystem::path> candidates;
    wchar_t windows_directory[MAX_PATH]{};
    const UINT windows_length = GetWindowsDirectoryW(
        windows_directory, static_cast<UINT>(std::size(windows_directory)));
    if (windows_length != 0 && windows_length < std::size(windows_directory)) {
        const std::filesystem::path system_root =
            std::filesystem::path(windows_directory).root_path();
        if (!system_root.empty() && !HasNonAscii(system_root.wstring())) {
            candidates.push_back(system_root / L"Temp" / L"AzurPromilia");
        }
    }
    const auto add_candidate = [&](const wchar_t* variable, const wchar_t* suffix) {
        const std::wstring base = EnvironmentValue(variable);
        if (base.empty()) return;
        std::filesystem::path candidate = std::filesystem::path(base) / suffix;
        if (candidate.is_absolute() && !HasNonAscii(candidate.wstring())) {
            candidates.push_back(std::move(candidate));
        }
    };
    add_candidate(L"ALLUSERSPROFILE", L"AzurPromilia\\Temp");
    add_candidate(L"PUBLIC", L"Temp\\AzurPromilia");
    return candidates;
}

bool PrepareLaunchTempDirectory(
    const std::filesystem::path& directory, DWORD& error) {
    error = ERROR_SUCCESS;
    std::error_code create_error;
    std::filesystem::create_directories(directory, create_error);
    if (create_error) {
        error = static_cast<DWORD>(create_error.value());
        return false;
    }

    // GetTempFileNameW creates a file, so success also proves the effective
    // token can write to the directory.  Remove the probe immediately.
    wchar_t probe_path[MAX_PATH]{};
    if (GetTempFileNameW(directory.c_str(), L"Cab", 0, probe_path) == 0) {
        error = GetLastError();
        return false;
    }
    if (DeleteFileW(probe_path) == FALSE) {
        error = GetLastError();
        return false;
    }
    return true;
}

bool PrepareDirectGameEnvironment(
    std::vector<wchar_t>& environment, DWORD& error, std::string& failure) {
    environment.clear();
    failure.clear();
    error = ERROR_SUCCESS;
    const std::wstring username = EnvironmentValue(L"USERNAME");
    const std::wstring temp = EnvironmentValue(L"TEMP");
    const std::wstring tmp = EnvironmentValue(L"TMP");
    // A non-ASCII USERNAME alone does not affect the shader cache location when
    // TEMP/TMP already point at ASCII directories.
    if (!HasNonAscii(temp) && !HasNonAscii(tmp) &&
        !(temp.empty() && tmp.empty() && HasNonAscii(username))) {
        return true;
    }

    std::filesystem::path safe_temp;
    DWORD candidate_error = ERROR_PATH_NOT_FOUND;
    for (const auto& candidate : LaunchTempCandidates()) {
        DWORD current_error{};
        if (PrepareLaunchTempDirectory(candidate, current_error)) {
            safe_temp = candidate;
            break;
        }
        if (current_error != ERROR_SUCCESS) candidate_error = current_error;
    }
    if (safe_temp.empty()) {
        error = candidate_error;
        failure = "no writable ASCII-safe game temp directory is available";
        return false;
    }
    if (!BuildLaunchEnvironment(safe_temp, environment, error)) {
        failure = "ASCII-safe game environment could not be constructed";
        return false;
    }
    return true;
}

class TaskLaunchSession final {
public:
    TaskLaunchSession() = default;
    ~TaskLaunchSession() { Cleanup(); }
    TaskLaunchSession(const TaskLaunchSession&) = delete;
    TaskLaunchSession& operator=(const TaskLaunchSession&) = delete;

    [[nodiscard]] bool Launch(
        const wchar_t* application_name,
        const wchar_t* arguments,
        const wchar_t* working_directory) noexcept {
        Cleanup();
        const DWORD attributes = GetFileAttributesW(application_name);
        if (attributes == INVALID_FILE_ATTRIBUTES || (attributes & FILE_ATTRIBUTE_DIRECTORY) != 0) {
            return false;
        }

        const HRESULT com_hr = CoInitializeEx(
            nullptr, COINIT_MULTITHREADED | COINIT_DISABLE_OLE1DDE);
        if (SUCCEEDED(com_hr)) {
            com_initialized_ = true;
        } else if (com_hr != RPC_E_CHANGED_MODE) {
            return false;
        }

        if (!LaunchWithCom(application_name, arguments, working_directory)) {
            Cleanup();
            return false;
        }
        return true;
    }

    void Cleanup() noexcept {
        if (root_folder_ && task_name_ != nullptr) {
            static_cast<void>(root_folder_->DeleteTask(task_name_, 0));
        }
        if (task_name_ != nullptr) {
            SysFreeString(task_name_);
            task_name_ = nullptr;
        }
        root_folder_.Reset();
        if (com_initialized_) {
            CoUninitialize();
            com_initialized_ = false;
        }
    }

private:
    [[nodiscard]] bool LaunchWithCom(
        const wchar_t* application_name,
        const wchar_t* arguments,
        const wchar_t* working_directory) noexcept {
        struct ScopedBstr final {
            BSTR value{};
            explicit ScopedBstr(const wchar_t* text) noexcept
                : value(text != nullptr ? SysAllocString(text) : nullptr) {}
            ~ScopedBstr() { if (value != nullptr) SysFreeString(value); }
            ScopedBstr(const ScopedBstr&) = delete;
            ScopedBstr& operator=(const ScopedBstr&) = delete;
        };

        using Microsoft::WRL::ComPtr;
        ComPtr<ITaskService> service;
        if (FAILED(CoCreateInstance(
                CLSID_TaskScheduler, nullptr, CLSCTX_INPROC_SERVER, IID_PPV_ARGS(&service))) ||
            !service) {
            return false;
        }

        VARIANT empty{};
        VariantInit(&empty);
        if (FAILED(service->Connect(empty, empty, empty, empty))) return false;

        ComPtr<ITaskFolder> root_folder;
        ScopedBstr root_path(L"\\");
        if (root_path.value == nullptr ||
            FAILED(service->GetFolder(root_path.value, &root_folder)) || !root_folder) {
            return false;
        }

        ComPtr<ITaskDefinition> definition;
        if (FAILED(service->NewTask(0, &definition)) || !definition) return false;

        ComPtr<IPrincipal> principal;
        if (FAILED(definition->get_Principal(&principal)) || !principal ||
            FAILED(principal->put_LogonType(TASK_LOGON_INTERACTIVE_TOKEN)) ||
            FAILED(principal->put_RunLevel(
                IsCurrentProcessElevated() ? TASK_RUNLEVEL_HIGHEST : TASK_RUNLEVEL_LUA))) {
            return false;
        }

        ComPtr<ITaskSettings> settings;
        if (FAILED(definition->get_Settings(&settings)) || !settings) return false;
        static_cast<void>(settings->put_Enabled(VARIANT_TRUE));
        static_cast<void>(settings->put_AllowDemandStart(VARIANT_TRUE));
        static_cast<void>(settings->put_DisallowStartIfOnBatteries(VARIANT_FALSE));
        static_cast<void>(settings->put_StopIfGoingOnBatteries(VARIANT_FALSE));
        static_cast<void>(settings->put_RunOnlyIfIdle(VARIANT_FALSE));
        static_cast<void>(settings->put_RunOnlyIfNetworkAvailable(VARIANT_FALSE));
        static_cast<void>(settings->put_StartWhenAvailable(VARIANT_FALSE));
        static_cast<void>(settings->put_MultipleInstances(TASK_INSTANCES_PARALLEL));
        static_cast<void>(settings->put_Priority(4));
        ScopedBstr no_limit(L"PT0S");
        if (no_limit.value != nullptr) {
            static_cast<void>(settings->put_ExecutionTimeLimit(no_limit.value));
        }

        ComPtr<IActionCollection> actions;
        ComPtr<IAction> action;
        ComPtr<IExecAction> exec_action;
        if (FAILED(definition->get_Actions(&actions)) || !actions ||
            FAILED(actions->Create(TASK_ACTION_EXEC, &action)) || !action ||
            FAILED(action.As(&exec_action)) || !exec_action) {
            return false;
        }

        ScopedBstr path_bstr(application_name);
        if (path_bstr.value == nullptr || FAILED(exec_action->put_Path(path_bstr.value))) {
            return false;
        }
        if (arguments != nullptr && *arguments != L'\0') {
            ScopedBstr args_bstr(arguments);
            if (args_bstr.value == nullptr ||
                FAILED(exec_action->put_Arguments(args_bstr.value))) {
                return false;
            }
        }
        if (working_directory != nullptr && *working_directory != L'\0') {
            ScopedBstr dir_bstr(working_directory);
            if (dir_bstr.value == nullptr ||
                FAILED(exec_action->put_WorkingDirectory(dir_bstr.value))) {
                return false;
            }
        }

        std::wstring name_storage;
        try {
            name_storage = L"Launch-" + std::to_wstring(GetCurrentProcessId()) + L"-" +
                std::to_wstring(GetTickCount64());
        } catch (...) {
            return false;
        }
        BSTR task_name = SysAllocString(name_storage.c_str());
        if (task_name == nullptr) return false;

        ComPtr<IRegisteredTask> registered;
        if (FAILED(root_folder->RegisterTaskDefinition(
                task_name, definition.Get(), TASK_CREATE_OR_UPDATE,
                empty, empty, TASK_LOGON_INTERACTIVE_TOKEN, empty, &registered)) ||
            !registered) {
            SysFreeString(task_name);
            return false;
        }

        root_folder_ = std::move(root_folder);
        task_name_ = task_name;

        ComPtr<IRunningTask> running;
        return SUCCEEDED(registered->Run(empty, &running));
    }

    Microsoft::WRL::ComPtr<ITaskFolder> root_folder_;
    BSTR task_name_{};
    bool com_initialized_{};
};

bool LaunchProcessForCapture(
    const wchar_t* application_name,
    const std::wstring& arguments,
    const std::wstring& command_line,
    DWORD creation_flags,
    const wchar_t* working_directory,
    PROCESS_INFORMATION& created,
    TaskLaunchSession& task_session,
    const bool use_task_scheduler,
    wchar_t* environment) noexcept {
    // A scheduled task action cannot carry an explicit environment block, so
    // the non-ASCII direct-launch path falls back to CreateProcessW.
    if (use_task_scheduler && environment == nullptr && creation_flags == 0 &&
        task_session.Launch(application_name, arguments.c_str(), working_directory)) {
        return true;
    }
    try {
        std::wstring mutable_command = command_line;
        STARTUPINFOW startup{.cb = sizeof(startup)};
        const DWORD environment_flags =
            environment == nullptr ? 0 : CREATE_UNICODE_ENVIRONMENT;
        return CreateProcessW(
            application_name, mutable_command.data(), nullptr, nullptr, FALSE,
            creation_flags | environment_flags, environment, working_directory,
            &startup, &created) != FALSE;
    } catch (...) {
        SetLastError(ERROR_OUTOFMEMORY);
        return false;
    }
}

}  // namespace

std::filesystem::path ResolveOverlayIniPath(const std::filesystem::path& explicit_path,
                                            const std::filesystem::path& log_directory) {
    if (!explicit_path.empty()) {
        return explicit_path;
    }

    std::error_code ini_ec;

    // The injector's own directory.  This is the anchor because the injector is
    // what the operator launches and what the build copies the ini next to -- not
    // because the mapping layer has any opinion about where config should live.
    //
    // GetModuleFileNameW(nullptr) resolves to the calling process' executable,
    // which for every front end of this library is the injector itself.
    std::wstring self(32768, L'\0');
    const DWORD self_length =
        ::GetModuleFileNameW(nullptr, self.data(), static_cast<DWORD>(self.size()));
    if (self_length != 0) {
        self.resize(self_length);
        std::filesystem::path beside_exe =
            std::filesystem::path(self).parent_path() / L"" ABC_BRAND_LOWER L"_overlay.ini";
        if (std::filesystem::exists(beside_exe, ini_ec)) {
            return beside_exe;
        }
    }

    // The image's own fallback location.  Checked so that a caller who deliberately
    // keeps the ini with the logs still gets it read, rather than being silently
    // ignored now that this helper exists.
    std::filesystem::path beside_logs = log_directory / L"" ABC_BRAND_LOWER L"_overlay.ini";
    if (!log_directory.empty() && std::filesystem::exists(beside_logs, ini_ec)) {
        return beside_logs;
    }

    // Nothing found: an empty path means the image uses its compiled-in defaults,
    // and it logs `present=0` when it does.  Returned rather than guessed at.
    return {};
}

AttachableProcess InspectAttachableProcess(DWORD process_id) noexcept {
    AttachableProcess result;
    result.process_id = process_id;
    if (process_id == 0 || process_id == GetCurrentProcessId()) {
        result.inspection_error = ERROR_INVALID_PARAMETER;
        return result;
    }
    Handle process(OpenProcess(PROCESS_QUERY_LIMITED_INFORMATION, FALSE, process_id));
    if (!process) {
        result.inspection_error = GetLastError();
        return result;
    }
    DWORD error{};
    result.owned_by_current_user = SameUser(process.Get(), error);
    if (error != ERROR_SUCCESS || !result.owned_by_current_user) {
        result.inspection_error = error;
        return result;
    }
    result.executable_path = ProcessPath(process.Get(), error);
    if (error != ERROR_SUCCESS) {
        result.inspection_error = error;
        return result;
    }
    result.executable_name = result.executable_path.filename().wstring();
    result.x64 = IsX64Process(process.Get(), error);
    if (error != ERROR_SUCCESS || !result.x64) {
        result.inspection_error = error;
        return result;
    }
    Handle attach_process = OpenProcessForAttach(process_id, error);
    result.inspection_error = attach_process ? ERROR_SUCCESS : error;
    return result;
}

std::vector<AttachableProcess> EnumerateAttachableProcesses(
    std::wstring_view executable_name) noexcept {
    std::vector<AttachableProcess> result;
    try {
        Handle snapshot(CreateToolhelp32Snapshot(TH32CS_SNAPPROCESS, 0));
        if (!snapshot) return result;
        PROCESSENTRY32W entry{.dwSize = sizeof(entry)};
        if (Process32FirstW(snapshot.Get(), &entry) == FALSE) return result;
        const std::wstring folded_requested = Fold(std::wstring(executable_name));
        do {
            if (folded_requested.empty() || Fold(entry.szExeFile) == folded_requested) {
                auto process = InspectAttachableProcess(entry.th32ProcessID);
                result.push_back(std::move(process));
            }
            entry.dwSize = sizeof(entry);
        } while (Process32NextW(snapshot.Get(), &entry) != FALSE);
    } catch (...) {
        result.clear();
    }
    std::sort(result.begin(), result.end(), [](const auto& left, const auto& right) {
        return left.process_id < right.process_id;
    });
    return result;
}

static ManualMapResult ManualMapRuntimeCoreLegacy(
    const ManualMapOptions& options, const AttachableProcess& inspected,
    const Handle& process, ParsedImage& parsed_image,
    DWORD start_rva, DWORD cxx_throw_rva,
    const std::filesystem::path& runtime_root,
    const std::filesystem::path& log_directory,
    const std::filesystem::path& attach_state) {
    ParsedImage* parsed = &parsed_image;
    auto* headers = Headers(parsed->mapped);
    std::string image_failure;
        void* remote_base = VirtualAllocEx(
            process.Get(), reinterpret_cast<void*>(headers->OptionalHeader.ImageBase),
            parsed->mapped.size(), MEM_COMMIT | MEM_RESERVE, PAGE_READWRITE);
        if (remote_base == nullptr) {
            remote_base = VirtualAllocEx(
                process.Get(), nullptr, parsed->mapped.size(),
                MEM_COMMIT | MEM_RESERVE, PAGE_READWRITE);
        }
        RemoteAllocation remote_image(process.Get(), remote_base, parsed->mapped.size());
        if (remote_image.address == nullptr) {
            return Failure(
                ManualMapError::AllocationFailure, GetLastError(),
                "remote core image could not be allocated");
        }
        const auto remote_image_address =
            reinterpret_cast<std::uintptr_t>(remote_image.address);
        if (!RelocateImage(parsed->mapped, remote_image_address, image_failure)) {
            return Failure(
                ManualMapError::ImageInvalid, ERROR_BAD_EXE_FORMAT,
                std::move(image_failure));
        }

        DWORD module_error{};
        auto modules = SnapshotModules(process.Get(), module_error);
        if (module_error != ERROR_SUCCESS) {
            return Failure(
                ManualMapError::DependencyFailure, module_error,
                "target modules could not be enumerated");
        }
        ImportOverride cxx_throw_override{
            .name = "_CxxThrowException",
            .address = remote_image_address + cxx_throw_rva,
        };
        DWORD import_error{};
        if (!ResolveImports(
                process.Get(), *parsed, modules, image_failure, import_error,
                &cxx_throw_override, true, inspected.executable_path.parent_path())) {
            return Failure(
                ManualMapError::DependencyFailure,
                import_error != ERROR_SUCCESS ? import_error : ERROR_MOD_NOT_FOUND,
                std::move(image_failure));
        }
        if (!cxx_throw_override.applied) {
            /* REFUSED, exactly as upstream does.  Do not soften this back into a
             * "skip the bridge" warning.
             *
             * A /MT (static CRT) image resolves _CxxThrowException at link time, so
             * there is no import entry to redirect and the bridge cannot be
             * installed.  This project used to accept such an image with a
             * "C++ exception bridge skipped" note, justified by the untested claim
             * that a static-CRT image has "no cross-module unwinding problem
             * either".  That claim is false: inside a manually mapped /MT image
             * NO C++ exception is caught at all -- a bare
             * `try { throw 42; } catch (...) {}` reached
             * std::terminate -> abort -> __fastfail(FAST_FAIL_FATAL_APP_EXIT) and
             * took the whole host process down with 0xC0000409.  That is the
             * reported symptom: the game exits silently a few seconds after
             * injection, because the first throw anywhere in the runtime kills it.
             *
             * Upstream makes this configuration impossible.  Accepting it is what
             * turned a manifest-data diagnostic into a dead host process, so the
             * refusal is restored. */
            return Failure(
                ManualMapError::ImageInvalid, ERROR_PROC_NOT_FOUND,
                "core image does not import _CxxThrowException");
        }
        headers = Headers(parsed->mapped);
        if (headers == nullptr || WriteProcessMemory(
                process.Get(), remote_image.address, parsed->mapped.data(),
                parsed->mapped.size(), nullptr) == FALSE) {
            return Failure(
                ManualMapError::WriteFailure, GetLastError(),
                "remote core image could not be written");
        }
        if (!ProtectImage(process.Get(), remote_image.address, parsed->mapped)) {
            return Failure(
                ManualMapError::ProtectionFailure, GetLastError(),
                "remote core section protections could not be applied");
        }

        std::vector<LocalModule> retained_ntdll;
        const auto remote_rtl_add = RemoteAddressForLocalProcedure(
            ResolveLocalExportDirect(
                GetModuleHandleW(L"ntdll.dll"), "RtlAddFunctionTable",
                std::nullopt, {}, retained_ntdll),
            modules);
        const auto remote_rtl_delete = RemoteAddressForLocalProcedure(
            ResolveLocalExportDirect(
                GetModuleHandleW(L"ntdll.dll"), "RtlDeleteFunctionTable",
                std::nullopt, {}, retained_ntdll),
            modules);
        if (!remote_rtl_add || !remote_rtl_delete) {
            return Failure(
                ManualMapError::BootstrapFailure, ERROR_PROC_NOT_FOUND,
                "remote unwind registration functions could not be resolved");
        }

        /* Both wide strings are allocated INSIDE the target process, because abi::StartInfo
         * stores pointers and the runtime dereferences them.  They must outlive the start
         * call, which is why they are RemoteAllocation locals here rather than being freed
         * after the struct is written.  This is upstream's arrangement verbatim; an earlier
         * version of this file inlined the paths into fixed-size arrays instead and asserted
         * in a comment that pointers could not be used. */
        RemoteAllocation remote_root = WriteRemoteWideString(process.Get(), runtime_root);
        RemoteAllocation remote_log = WriteRemoteWideString(process.Get(), log_directory);
        if (remote_root.address == nullptr || remote_log.address == nullptr) {
            return Failure(
                ManualMapError::AllocationFailure, GetLastError(),
                "remote runtime paths could not be allocated");
        }
        DWORD snapshot_error{};
        modules = SnapshotModules(process.Get(), snapshot_error);
        const auto main_module = modules.find(Fold(inspected.executable_name));
        if (snapshot_error != ERROR_SUCCESS || main_module == modules.end()) {
            return Failure(
                ManualMapError::BootstrapFailure,
                snapshot_error == ERROR_SUCCESS ? ERROR_MOD_NOT_FOUND : snapshot_error,
                "target main module could not be resolved");
        }

        const abi::StartInfo start_info{
            .struct_size = abi::kStartInfoV1Size,
            .bootstrap_abi_version = abi::kBootstrapAbiVersion,
            .bootstrap_type = abi::kBootstrapTypeExternal,
            .flags = abi::kStartFlagCompatibilityMode,
            .bootstrap_module = nullptr,
            .game_module = reinterpret_cast<HMODULE>(main_module->second.base),
            .runtime_root = reinterpret_cast<const WCHAR*>(remote_root.address),
            .log_directory = reinterpret_cast<const WCHAR*>(remote_log.address),
            .external_stop_event = nullptr,
        };
        RemoteAllocation remote_start_info(
            process.Get(), VirtualAllocEx(
                process.Get(), nullptr, sizeof(start_info),
                MEM_COMMIT | MEM_RESERVE, PAGE_READWRITE), sizeof(start_info));
        if (remote_start_info.address == nullptr || WriteProcessMemory(
                process.Get(), remote_start_info.address, &start_info,
                sizeof(start_info), nullptr) == FALSE) {
            return Failure(
                ManualMapError::WriteFailure, GetLastError(),
                "remote " ABC_BRAND_PASCAL "StartInfo could not be written");
        }

        const auto& exception =
            headers->OptionalHeader.DataDirectory[IMAGE_DIRECTORY_ENTRY_EXCEPTION];
        const auto& tls = headers->OptionalHeader.DataDirectory[IMAGE_DIRECTORY_ENTRY_TLS];
        if (headers->OptionalHeader.AddressOfEntryPoint >= parsed->mapped.size() ||
            (exception.VirtualAddress != 0 &&
                (exception.Size == 0 ||
                 exception.Size % sizeof(IMAGE_RUNTIME_FUNCTION_ENTRY) != 0 ||
                 Rva<std::byte>(
                     parsed->mapped, exception.VirtualAddress, exception.Size) == nullptr))) {
            return Failure(
                ManualMapError::ImageInvalid, ERROR_BAD_EXE_FORMAT,
                "core entry point or exception directory is invalid");
        }
        std::uint64_t tls_callbacks{};
        if (tls.VirtualAddress != 0) {
            const auto* tls_directory = Rva<IMAGE_TLS_DIRECTORY64>(
                parsed->mapped, tls.VirtualAddress);
            if (tls.Size < sizeof(IMAGE_TLS_DIRECTORY64) || tls_directory == nullptr) {
                return Failure(
                    ManualMapError::ImageInvalid, ERROR_BAD_EXE_FORMAT,
                    "core TLS directory is outside the image");
            }
            tls_callbacks = tls_directory->AddressOfCallBacks;
            if (tls_callbacks != 0) {
                if (tls_callbacks < remote_image_address ||
                    tls_callbacks >= remote_image_address + parsed->mapped.size()) {
                    return Failure(
                        ManualMapError::ImageInvalid, ERROR_BAD_EXE_FORMAT,
                        "core TLS callback table is outside the image");
                }
                const auto callback_rva = static_cast<DWORD>(
                    tls_callbacks - remote_image_address);
                const std::size_t maximum_callbacks = (std::min)(
                    (parsed->mapped.size() - callback_rva) / sizeof(std::uint64_t),
                    static_cast<std::size_t>(4096));
                bool terminated{};
                for (std::size_t index = 0; index < maximum_callbacks; ++index) {
                    const auto* callback = Rva<std::uint64_t>(
                        parsed->mapped,
                        callback_rva + static_cast<DWORD>(index * sizeof(std::uint64_t)));
                    if (callback == nullptr) break;
                    if (*callback == 0) {
                        terminated = true;
                        break;
                    }
                    if (*callback < remote_image_address ||
                        *callback >= remote_image_address + parsed->mapped.size()) {
                        return Failure(
                            ManualMapError::ImageInvalid, ERROR_BAD_EXE_FORMAT,
                            "core TLS callback target is outside the image");
                    }
                }
                if (!terminated) {
                    return Failure(
                        ManualMapError::ImageInvalid, ERROR_BAD_EXE_FORMAT,
                        "core TLS callback table is not terminated");
                }
            }
        }
        RemoteBootstrapContext context{
            .image_base = remote_image_address,
            .exception_table = exception.VirtualAddress == 0
                ? 0 : remote_image_address + exception.VirtualAddress,
            .exception_count = exception.Size / sizeof(IMAGE_RUNTIME_FUNCTION_ENTRY),
            .rtl_add_function_table = *remote_rtl_add,
            .rtl_delete_function_table = *remote_rtl_delete,
            .tls_callbacks = tls_callbacks,
            .entry_point = headers->OptionalHeader.AddressOfEntryPoint == 0
                ? 0 : remote_image_address + headers->OptionalHeader.AddressOfEntryPoint,
            .core_start = remote_image_address + start_rva,
            .start_info = reinterpret_cast<std::uintptr_t>(remote_start_info.address),
        };
        RemoteAllocation remote_context(
            process.Get(), VirtualAllocEx(
                process.Get(), nullptr, sizeof(context),
                MEM_COMMIT | MEM_RESERVE, PAGE_READWRITE), sizeof(context));
        if (remote_context.address == nullptr || WriteProcessMemory(
                process.Get(), remote_context.address, &context, sizeof(context), nullptr) == FALSE) {
            return Failure(
                ManualMapError::WriteFailure, GetLastError(),
                "remote bootstrap context could not be written");
        }

        const auto* bootstrap_begin = reinterpret_cast<const std::byte*>(
            reinterpret_cast<const void*>(&ABC_BRAND_SYMBOL(RemoteBootstrapBegin)));
        const auto* bootstrap_end = reinterpret_cast<const std::byte*>(
            reinterpret_cast<const void*>(&ABC_BRAND_SYMBOL(RemoteBootstrapEnd)));
        if (bootstrap_end <= bootstrap_begin ||
            static_cast<std::size_t>(bootstrap_end - bootstrap_begin) > 4096) {
            return Failure(
                ManualMapError::BootstrapFailure, ERROR_INVALID_ADDRESS,
                "remote bootstrap code range is invalid");
        }
        const std::size_t bootstrap_size =
            static_cast<std::size_t>(bootstrap_end - bootstrap_begin);
        RemoteAllocation remote_bootstrap(
            process.Get(), VirtualAllocEx(
                process.Get(), nullptr, bootstrap_size,
                MEM_COMMIT | MEM_RESERVE, PAGE_READWRITE), bootstrap_size);
        if (remote_bootstrap.address == nullptr || WriteProcessMemory(
                process.Get(), remote_bootstrap.address, bootstrap_begin,
                bootstrap_size, nullptr) == FALSE) {
            return Failure(
                ManualMapError::WriteFailure, GetLastError(),
                "remote bootstrap code could not be written");
        }
        DWORD previous{};
        if (VirtualProtectEx(
                process.Get(), remote_bootstrap.address, bootstrap_size,
                PAGE_EXECUTE_READ, &previous) == FALSE ||
            FlushInstructionCache(
                process.Get(), remote_bootstrap.address, bootstrap_size) == FALSE) {
            return Failure(
                ManualMapError::ProtectionFailure, GetLastError(),
                "remote bootstrap code could not be made executable");
        }

        Handle thread(CreateRemoteThread(
            process.Get(), nullptr, 0,
            reinterpret_cast<LPTHREAD_START_ROUTINE>(remote_bootstrap.address),
            remote_context.address, 0, nullptr));
        if (!thread) {
            return Failure(
                ManualMapError::BootstrapFailure, GetLastError(),
                "remote bootstrap thread could not be created");
        }
        const auto bounded_timeout = std::clamp<std::int64_t>(
            options.timeout.count(), 1, static_cast<std::int64_t>(INFINITE - 1));
        const DWORD wait = WaitForSingleObject(
            thread.Get(), static_cast<DWORD>(bounded_timeout));
        if (wait != WAIT_OBJECT_0) {
            remote_image.retained = true;
        std::uint64_t creation_time{};
        if (QueryCreationTime(process.Get(), creation_time)) {
            static_cast<void>(WriteAttachRecord(
                attach_state,
                AttachRecord{
                    kAttachRecordVersion,
                    GetProcessId(process.Get()),
                    creation_time,
                    remote_image_address}));
        }
            remote_context.retained = true;
            remote_bootstrap.retained = true;
            remote_start_info.retained = true;
            remote_root.retained = true;
            remote_log.retained = true;
            return Failure(
                ManualMapError::Timeout,
                wait == WAIT_FAILED ? GetLastError() : ERROR_TIMEOUT,
                "remote bootstrap did not complete before the timeout",
                ERROR_TIMEOUT, remote_image_address);
        }
        DWORD thread_exit_code{STILL_ACTIVE};
        const bool thread_exit_available =
            GetExitCodeThread(thread.Get(), &thread_exit_code) != FALSE;
        const DWORD thread_exit_error =
            thread_exit_available ? ERROR_SUCCESS : GetLastError();
        if (ReadProcessMemory(
            process.Get(), remote_context.address, &context, sizeof(context), nullptr) == FALSE) {
            if (thread_exit_available && thread_exit_code != ERROR_SUCCESS) {
                return Failure(
                    ManualMapError::BootstrapFailure, thread_exit_code,
                    "remote bootstrap thread terminated unexpectedly (exit=" +
                        std::to_string(thread_exit_code) + ")",
                    thread_exit_code, remote_image_address);
            }
            return Failure(
                ManualMapError::BootstrapFailure, GetLastError(),
                "remote bootstrap result could not be read");
        }
        if (context.bootstrap_error != ERROR_SUCCESS ||
            context.runtime_start_error != ERROR_SUCCESS) {
            const DWORD error = context.bootstrap_error != ERROR_SUCCESS
                ? context.bootstrap_error : context.runtime_start_error;
            return Failure(
                ManualMapError::BootstrapFailure, error,
                ABC_BRAND_PASCAL " overlay initialization failed in the target process",
                context.runtime_start_error, remote_image_address);
        }
        if (!thread_exit_available || thread_exit_code != ERROR_SUCCESS) {
            return Failure(
                ManualMapError::BootstrapFailure,
                thread_exit_available ? thread_exit_code : thread_exit_error,
                "remote bootstrap thread terminated unexpectedly (exit=" +
                    std::to_string(thread_exit_code) + ")",
                thread_exit_available ? thread_exit_code : ERROR_UNHANDLED_EXCEPTION,
                remote_image_address);
        }
        remote_image.retained = true;
        std::uint64_t creation_time{};
        if (QueryCreationTime(process.Get(), creation_time)) {
            static_cast<void>(WriteAttachRecord(
                attach_state,
                AttachRecord{
                    kAttachRecordVersion,
                    GetProcessId(process.Get()),
                    creation_time,
                    remote_image_address}));
        }
        return {ManualMapError::None, ERROR_SUCCESS, ERROR_SUCCESS,
                remote_image_address, ABC_BRAND_PASCAL " overlay attached"};
}

static ManualMapResult ManualMapRuntimeCoreWithHandle(
    const ManualMapOptions& options, const AttachableProcess& inspected,
    const Handle& process) noexcept {
    try {
        const auto runtime_root = options.runtime_root.empty()
            ? std::filesystem::absolute(options.core_path).parent_path()
            : std::filesystem::absolute(options.runtime_root);
        const auto log_directory = options.log_directory.empty()
            ? runtime_root / L"logs" : std::filesystem::absolute(options.log_directory);
        const auto attach_state = AttachRecordPath(runtime_root);

        if (HasMappedCore(process.Get(), attach_state)) {
            return Failure(
                ManualMapError::AlreadyAttached, ERROR_ALREADY_EXISTS,
                "an externally mapped " ABC_BRAND_PASCAL " overlay is already present");
        }

        std::string image_failure;
        auto parsed = ParseImage(options.core_path, image_failure);
        if (!parsed) {
            return Failure(
                ManualMapError::ImageInvalid, ERROR_BAD_EXE_FORMAT,
                std::move(image_failure));
        }
        auto* headers = Headers(parsed->mapped);
        const auto start_rva = ExportRva(parsed->mapped, abi::kCoreStartEntry);
        if (headers == nullptr || !start_rva) {
            return Failure(
                ManualMapError::ImageInvalid, ERROR_PROC_NOT_FOUND,
                "core image does not export " ABC_BRAND_PASCAL "Start");
        }

        const auto& source_tls =
            headers->OptionalHeader.DataDirectory[IMAGE_DIRECTORY_ENTRY_TLS];
        if (source_tls.VirtualAddress != 0) {
            const auto* source_tls_directory = Rva<IMAGE_TLS_DIRECTORY64>(
                parsed->mapped, source_tls.VirtualAddress);
            if (source_tls.Size < sizeof(IMAGE_TLS_DIRECTORY64) ||
                source_tls_directory == nullptr) {
                return Failure(
                    ManualMapError::ImageInvalid, ERROR_BAD_EXE_FORMAT,
                    "core TLS directory is outside the image");
            }
            if (source_tls_directory->StartAddressOfRawData !=
                    source_tls_directory->EndAddressOfRawData ||
                source_tls_directory->SizeOfZeroFill != 0) {
                return Failure(
                    ManualMapError::ImageInvalid, ERROR_NOT_SUPPORTED,
                    "core image requires loader-managed static TLS");
            }
        }

        const auto cxx_throw_rva = ExportRva(
            parsed->mapped, abi::kCoreManualMapCxxThrowEntry);
        if (!cxx_throw_rva) {
            return Failure(
                ManualMapError::ImageInvalid, ERROR_PROC_NOT_FOUND,
                "core image does not export the manual-map C++ exception bridge");
        }

        if (options.compatibility_mode) {
            return ManualMapRuntimeCoreLegacy(
                options, inspected, process, *parsed, *start_rva, *cxx_throw_rva,
                runtime_root, log_directory, attach_state);
        }

        const auto layout = BuildMappingLayout(*headers);
        if (!layout) {
            return Failure(
                ManualMapError::ImageInvalid, ERROR_BAD_EXE_FORMAT,
                "core image size cannot be expressed as a remote mapping");
        }
        const std::size_t page = layout->page_size;
        const auto page_count = [page](std::size_t bytes) {
            return bytes == 0 ? std::size_t{0} : (bytes + page - 1) / page;
        };

        const std::wstring root_text = runtime_root.wstring();
        const std::wstring log_text = log_directory.wstring();
        const std::size_t root_bytes = (root_text.size() + 1) * sizeof(wchar_t);
        const std::size_t log_bytes = (log_text.size() + 1) * sizeof(wchar_t);
        const std::size_t string_pages = page_count(root_bytes + log_bytes);
        if (string_pages == 0 || string_pages > 8) {
            return Failure(
                ManualMapError::AllocationFailure, ERROR_INSUFFICIENT_BUFFER,
                "runtime paths do not fit the mapped view");
        }

        AddressPerturbation perturbation;
        perturbation.Bind(process.Get());

        DWORD chunk_error{};
        perturbation.ReserveBeforeMapping();
        RemoteChunk image_chunk;
        const std::size_t image_padding = RandomPages(0, 4);
        if (!image_chunk.Create(
                process.Get(), layout->image_size + image_padding * page, chunk_error)) {
            return Failure(
                ManualMapError::AllocationFailure, chunk_error,
                "remote core mapping could not be created");
        }
        const auto remote_image_address =
            reinterpret_cast<std::uintptr_t>(image_chunk.Remote());
        if (!RelocateImage(parsed->mapped, remote_image_address, image_failure)) {
            return Failure(
                ManualMapError::ImageInvalid, ERROR_BAD_EXE_FORMAT,
                std::move(image_failure));
        }

        perturbation.ReserveBeforeMapping();
        RemoteChunk strings_chunk;
        const std::size_t strings_offset = RandomPages(0, 2) * page;
        if (!strings_chunk.Create(
                process.Get(),
                strings_offset + string_pages * page + RandomPages(0, 2) * page,
                chunk_error)) {
            return Failure(
                ManualMapError::AllocationFailure, chunk_error,
                "remote runtime path strings could not be mapped");
        }

        perturbation.ReserveBeforeMapping();
        RemoteChunk start_info_chunk;
        const std::size_t start_info_offset = RandomPages(0, 1) * page;
        if (!start_info_chunk.Create(
                process.Get(),
                start_info_offset + page + RandomPages(0, 1) * page, chunk_error)) {
            return Failure(
                ManualMapError::AllocationFailure, chunk_error,
                "remote " ABC_BRAND_PASCAL "StartInfo could not be mapped");
        }

        perturbation.ReserveBeforeMapping();
        RemoteChunk stub_chunk;
        const std::size_t stub_offset = RandomPages(0, 1) * page;
        if (!stub_chunk.Create(
                process.Get(),
                stub_offset + page + RandomPages(0, 1) * page, chunk_error)) {
            return Failure(
                ManualMapError::AllocationFailure, chunk_error,
                "remote bootstrap code could not be mapped");
        }

        perturbation.ReserveBeforeMapping();
        RemoteChunk context_chunk;
        const std::size_t context_offset = RandomPages(0, 1) * page;
        if (!context_chunk.Create(
                process.Get(),
                context_offset + page + RandomPages(0, 1) * page, chunk_error)) {
            return Failure(
                ManualMapError::AllocationFailure, chunk_error,
                "remote bootstrap context could not be mapped");
        }
        perturbation.Release();

        const auto offset_address = [](const RemoteChunk& chunk, std::size_t offset) {
            return reinterpret_cast<std::uintptr_t>(chunk.Remote()) + offset;
        };
        const auto offset_bytes = [](const RemoteChunk& chunk, std::size_t offset) {
            return static_cast<std::byte*>(chunk.Local()) + offset;
        };

        DWORD module_error{};
        auto modules = SnapshotModules(process.Get(), module_error);
        if (module_error != ERROR_SUCCESS) {
            return Failure(
                ManualMapError::DependencyFailure, module_error,
                "target modules could not be enumerated");
        }
        ImportOverride cxx_throw_override{
            .name = "_CxxThrowException",
            .address = remote_image_address + *cxx_throw_rva,
        };
        DWORD import_error{};
        if (!ResolveImports(
                process.Get(), *parsed, modules, image_failure, import_error,
                &cxx_throw_override, false, inspected.executable_path.parent_path())) {
            return Failure(
                ManualMapError::DependencyFailure,
                import_error != ERROR_SUCCESS ? import_error : ERROR_MOD_NOT_FOUND,
                std::move(image_failure));
        }
        if (!cxx_throw_override.applied) {
            return Failure(
                ManualMapError::ImageInvalid, ERROR_PROC_NOT_FOUND,
                "core image does not import _CxxThrowException");
        }
        headers = Headers(parsed->mapped);
        if (headers == nullptr) {
            return Failure(
                ManualMapError::ImageInvalid, ERROR_BAD_EXE_FORMAT,
                "core image headers became invalid during relocation");
        }
        std::memcpy(image_chunk.Local(), parsed->mapped.data(), parsed->mapped.size());

        std::memcpy(offset_bytes(strings_chunk, strings_offset), root_text.c_str(), root_bytes);
        std::memcpy(
            offset_bytes(strings_chunk, strings_offset) + root_bytes,
            log_text.c_str(), log_bytes);

        std::vector<LocalModule> retained_ntdll;
        const auto remote_rtl_add = RemoteAddressForLocalProcedure(
            ResolveLocalExportDirect(
                GetModuleHandleW(L"ntdll.dll"), "RtlAddFunctionTable",
                std::nullopt, {}, retained_ntdll),
            modules);
        const auto remote_rtl_delete = RemoteAddressForLocalProcedure(
            ResolveLocalExportDirect(
                GetModuleHandleW(L"ntdll.dll"), "RtlDeleteFunctionTable",
                std::nullopt, {}, retained_ntdll),
            modules);
        if (!remote_rtl_add || !remote_rtl_delete) {
            return Failure(
                ManualMapError::BootstrapFailure, ERROR_PROC_NOT_FOUND,
                "remote unwind registration functions could not be resolved");
        }

        DWORD snapshot_error{};
        modules = SnapshotModules(process.Get(), snapshot_error);
        const auto main_module = modules.find(Fold(inspected.executable_name));
        if (snapshot_error != ERROR_SUCCESS || main_module == modules.end()) {
            return Failure(
                ManualMapError::BootstrapFailure,
                snapshot_error == ERROR_SUCCESS ? ERROR_MOD_NOT_FOUND : snapshot_error,
                "target main module could not be resolved");
        }

        const abi::StartInfo start_info{
            .struct_size = abi::kStartInfoV1Size,
            .bootstrap_abi_version = abi::kBootstrapAbiVersion,
            .bootstrap_type = abi::kBootstrapTypeExternal,
            .flags = 0,
            .bootstrap_module = nullptr,
            .game_module = reinterpret_cast<HMODULE>(main_module->second.base),
            .runtime_root = reinterpret_cast<const WCHAR*>(
                offset_address(strings_chunk, strings_offset)),
            .log_directory = reinterpret_cast<const WCHAR*>(
                offset_address(strings_chunk, strings_offset) + root_bytes),
            .external_stop_event = nullptr,
        };
        std::memcpy(offset_bytes(start_info_chunk, start_info_offset),
                    &start_info, sizeof(start_info));

        const auto& exception =
            headers->OptionalHeader.DataDirectory[IMAGE_DIRECTORY_ENTRY_EXCEPTION];
        const auto& tls = headers->OptionalHeader.DataDirectory[IMAGE_DIRECTORY_ENTRY_TLS];
        if (headers->OptionalHeader.AddressOfEntryPoint >= parsed->mapped.size() ||
            (exception.VirtualAddress != 0 &&
                (exception.Size == 0 ||
                 exception.Size % sizeof(IMAGE_RUNTIME_FUNCTION_ENTRY) != 0 ||
                 Rva<std::byte>(
                     parsed->mapped, exception.VirtualAddress, exception.Size) == nullptr))) {
            return Failure(
                ManualMapError::ImageInvalid, ERROR_BAD_EXE_FORMAT,
                "core entry point or exception directory is invalid");
        }
        std::uint64_t tls_callbacks{};
        if (tls.VirtualAddress != 0) {
            const auto* tls_directory = Rva<IMAGE_TLS_DIRECTORY64>(
                parsed->mapped, tls.VirtualAddress);
            if (tls.Size < sizeof(IMAGE_TLS_DIRECTORY64) || tls_directory == nullptr) {
                return Failure(
                    ManualMapError::ImageInvalid, ERROR_BAD_EXE_FORMAT,
                    "core TLS directory is outside the image");
            }
            tls_callbacks = tls_directory->AddressOfCallBacks;
            if (tls_callbacks != 0) {
                if (tls_callbacks < remote_image_address ||
                    tls_callbacks >= remote_image_address + parsed->mapped.size()) {
                    return Failure(
                        ManualMapError::ImageInvalid, ERROR_BAD_EXE_FORMAT,
                        "core TLS callback table is outside the image");
                }
                const auto callback_rva = static_cast<DWORD>(
                    tls_callbacks - remote_image_address);
                const std::size_t maximum_callbacks = (std::min)(
                    (parsed->mapped.size() - callback_rva) / sizeof(std::uint64_t),
                    static_cast<std::size_t>(4096));
                bool terminated{};
                for (std::size_t index = 0; index < maximum_callbacks; ++index) {
                    const auto* callback = Rva<std::uint64_t>(
                        parsed->mapped,
                        callback_rva + static_cast<DWORD>(index * sizeof(std::uint64_t)));
                    if (callback == nullptr) break;
                    if (*callback == 0) {
                        terminated = true;
                        break;
                    }
                    if (*callback < remote_image_address ||
                        *callback >= remote_image_address + parsed->mapped.size()) {
                        return Failure(
                            ManualMapError::ImageInvalid, ERROR_BAD_EXE_FORMAT,
                            "core TLS callback target is outside the image");
                    }
                }
                if (!terminated) {
                    return Failure(
                        ManualMapError::ImageInvalid, ERROR_BAD_EXE_FORMAT,
                        "core TLS callback table is not terminated");
                }
            }
        }
        RemoteBootstrapContext context{
            .image_base = remote_image_address,
            .exception_table = exception.VirtualAddress == 0
                ? 0 : remote_image_address + exception.VirtualAddress,
            .exception_count = exception.Size / sizeof(IMAGE_RUNTIME_FUNCTION_ENTRY),
            .rtl_add_function_table = *remote_rtl_add,
            .rtl_delete_function_table = *remote_rtl_delete,
            .tls_callbacks = tls_callbacks,
            .entry_point = headers->OptionalHeader.AddressOfEntryPoint == 0
                ? 0 : remote_image_address + headers->OptionalHeader.AddressOfEntryPoint,
            .core_start = remote_image_address + *start_rva,
            .start_info = offset_address(start_info_chunk, start_info_offset),
        };
        std::memcpy(offset_bytes(context_chunk, context_offset), &context, sizeof(context));

        const auto* bootstrap_begin = reinterpret_cast<const std::byte*>(
            reinterpret_cast<const void*>(&ABC_BRAND_SYMBOL(RemoteBootstrapBegin)));
        const auto* bootstrap_end = reinterpret_cast<const std::byte*>(
            reinterpret_cast<const void*>(&ABC_BRAND_SYMBOL(RemoteBootstrapEnd)));
        if (bootstrap_end <= bootstrap_begin ||
            static_cast<std::size_t>(bootstrap_end - bootstrap_begin) > page) {
            return Failure(
                ManualMapError::BootstrapFailure, ERROR_INVALID_ADDRESS,
                "remote bootstrap code range is invalid");
        }
        std::memcpy(
            offset_bytes(stub_chunk, stub_offset), bootstrap_begin,
            static_cast<std::size_t>(bootstrap_end - bootstrap_begin));

        if (!ProtectMappedImage(image_chunk, *layout, parsed->mapped) ||
            !strings_chunk.Protect(strings_offset, string_pages * page, PAGE_READONLY) ||
            !start_info_chunk.Protect(start_info_offset, page, PAGE_READONLY) ||
            !stub_chunk.Protect(stub_offset, page, PAGE_EXECUTE_READ) ||
            !context_chunk.Protect(context_offset, page, PAGE_READWRITE) ||
            FlushInstructionCache(
                process.Get(),
                reinterpret_cast<const void*>(offset_address(stub_chunk, stub_offset)),
                page) == FALSE) {
            return Failure(
                ManualMapError::ProtectionFailure, GetLastError(),
                "remote core section protections could not be applied");
        }

        const auto remote_context_address = offset_address(context_chunk, context_offset);
        Handle thread(CreateRemoteThreadHidden(
            process.Get(), reinterpret_cast<void*>(offset_address(stub_chunk, stub_offset)),
            reinterpret_cast<void*>(remote_context_address)));
        if (!thread) {
            return Failure(
                ManualMapError::BootstrapFailure, GetLastError(),
                "remote bootstrap thread could not be created");
        }
        const auto bounded_timeout = std::clamp<std::int64_t>(
            options.timeout.count(), 1, static_cast<std::int64_t>(INFINITE - 1));
        const DWORD wait = WaitForSingleObject(
            thread.Get(), static_cast<DWORD>(bounded_timeout));
        if (wait != WAIT_OBJECT_0) {
            image_chunk.KeepRemote();
            strings_chunk.KeepRemote();
            start_info_chunk.KeepRemote();
            stub_chunk.KeepRemote();
            context_chunk.KeepRemote();
            return Failure(
                ManualMapError::Timeout,
                wait == WAIT_FAILED ? GetLastError() : ERROR_TIMEOUT,
                "remote bootstrap did not complete before the timeout",
                ERROR_TIMEOUT, remote_image_address);
        }
        DWORD thread_exit_code{STILL_ACTIVE};
        const bool thread_exit_available =
            GetExitCodeThread(thread.Get(), &thread_exit_code) != FALSE;
        const DWORD thread_exit_error =
            thread_exit_available ? ERROR_SUCCESS : GetLastError();
        std::memcpy(
            &context, offset_bytes(context_chunk, context_offset), sizeof(context));
        if (context.bootstrap_error != ERROR_SUCCESS ||
            context.runtime_start_error != ERROR_SUCCESS) {
            const DWORD error = context.bootstrap_error != ERROR_SUCCESS
                ? context.bootstrap_error : context.runtime_start_error;
            return Failure(
                ManualMapError::BootstrapFailure, error,
                ABC_BRAND_PASCAL " overlay initialization failed in the target process",
                context.runtime_start_error, remote_image_address);
        }
        if (!thread_exit_available || thread_exit_code != ERROR_SUCCESS) {
            return Failure(
                ManualMapError::BootstrapFailure,
                thread_exit_available ? thread_exit_code : thread_exit_error,
                "remote bootstrap thread terminated unexpectedly (exit=" +
                    std::to_string(thread_exit_code) + ")",
                thread_exit_available ? thread_exit_code : ERROR_UNHANDLED_EXCEPTION,
                remote_image_address);
        }
        const bool scrubbed = ScrubMappedImage(image_chunk, *layout, parsed->mapped);
        strings_chunk.Reset();
        start_info_chunk.Reset();
        stub_chunk.Reset();
        context_chunk.Reset();
        image_chunk.KeepRemote();
        if (!scrubbed) {
            return Failure(
                ManualMapError::WriteFailure, ERROR_INVALID_DATA,
                "mapped overlay could not be scrubbed after start",
                ERROR_SUCCESS, remote_image_address);
        }

        std::uint64_t creation_time{};
        if (QueryCreationTime(process.Get(), creation_time)) {
            static_cast<void>(WriteAttachRecord(
                attach_state,
                AttachRecord{
                    kAttachRecordVersion,
                    GetProcessId(process.Get()),
                    creation_time,
                    remote_image_address}));
        }
        return {ManualMapError::None, ERROR_SUCCESS, ERROR_SUCCESS,
                remote_image_address, ABC_BRAND_PASCAL " overlay attached"};
    } catch (...) {
        return Failure(
            ManualMapError::ImageInvalid, ERROR_UNHANDLED_EXCEPTION,
            "manual-map attach raised an unexpected exception");
    }
}

ManualMapResult ManualMapRuntimeCore(const ManualMapOptions& options) noexcept {
    try {
        if (options.process_id == 0 || options.core_path.empty()) {
            return Failure(
                ManualMapError::ProcessUnavailable, ERROR_INVALID_PARAMETER,
                "manual-map options are incomplete");
        }
        const AttachableProcess inspected = InspectAttachableProcess(options.process_id);
        if (inspected.inspection_error != ERROR_SUCCESS) {
            return Failure(
                inspected.inspection_error == ERROR_ACCESS_DENIED
                    ? ManualMapError::AccessDenied : ManualMapError::ProcessUnavailable,
                inspected.inspection_error,
                inspected.inspection_error == ERROR_ACCESS_DENIED
                    ? "target process denied the access required for attach"
                    : "target process could not be inspected");
        }
        if (!inspected.owned_by_current_user) {
            return Failure(
                ManualMapError::DifferentUser, ERROR_ACCESS_DENIED,
                "target process is owned by a different user");
        }
        if (!inspected.x64) {
            return Failure(
                ManualMapError::IncompatibleArchitecture, ERROR_BAD_EXE_FORMAT,
                "target process is not x64");
        }

        DWORD open_error{};
        Handle process = OpenProcessForAttach(options.process_id, open_error);
        if (!process) {
            return Failure(
                open_error == ERROR_ACCESS_DENIED ? ManualMapError::AccessDenied
                                                  : ManualMapError::ProcessUnavailable,
                open_error, "target process could not be opened for attach");
        }
        return ManualMapRuntimeCoreWithHandle(options, inspected, process);
    } catch (...) {
        return Failure(
            ManualMapError::ProcessUnavailable, ERROR_UNHANDLED_EXCEPTION,
            "manual-map target inspection raised an unexpected exception");
    }
}

ManualMapLaunchResult LaunchAndManualMapRuntimeCore(
    const ManualMapLaunchOptions& options, std::stop_token stop) noexcept {
    ManualMapLaunchResult result;
    try {
        const auto cancelled = [&] {
            result.mapping = Failure(ManualMapError::ProcessControlFailure, ERROR_CANCELLED,
                "launch attachment was cancelled before mapping");
            return result;
        };
        if (stop.stop_requested()) return cancelled();
        if (options.launcher_path.empty() || options.target_executable_name.empty() ||
            options.manual_map.core_path.empty()) {
            result.mapping = Failure(
                ManualMapError::ProcessLaunchFailure, ERROR_INVALID_PARAMETER,
                "launcher capture options are incomplete");
            return result;
        }

        const std::filesystem::path launcher =
            std::filesystem::absolute(options.launcher_path);
        const std::filesystem::path working_directory = options.working_directory.empty()
            ? launcher.parent_path() : std::filesystem::absolute(options.working_directory);
        std::wstring command_line = L"\"" + launcher.wstring() + L"\"";
        if (!options.launcher_arguments.empty()) {
            command_line.push_back(L' ');
            command_line.append(options.launcher_arguments);
        }

        if (stop.stop_requested()) return cancelled();
        const std::wstring requested_target = Fold(options.target_executable_name);
        const bool direct_launch = Fold(launcher.filename().wstring()) == requested_target;
        DWORD launcher_cleanup_error{};
        if (!direct_launch &&
            !TerminateExistingLauncherProcesses(
                launcher.parent_path(), launcher_cleanup_error)) {
            result.mapping = Failure(
                ManualMapError::ProcessControlFailure, launcher_cleanup_error,
                "existing official launcher processes could not be enumerated before launch");
            return result;
        }

        std::vector<wchar_t> launch_environment;
        // Only direct launches skip the official launcher's TEMP/TMP setup.
        if (direct_launch) {
            DWORD environment_error{};
            std::string environment_failure;
            if (!PrepareDirectGameEnvironment(
                    launch_environment, environment_error, environment_failure)) {
                result.mapping = Failure(
                    ManualMapError::ProcessLaunchFailure,
                    environment_error != ERROR_SUCCESS
                        ? environment_error : ERROR_GEN_FAILURE,
                    environment_failure);
                return result;
            }
        }

        // Debugger and Job membership both alter launcher-visible process state.
        DWORD snapshot_error{};
        const auto existing_targets = SnapshotProcessIds(
            options.target_executable_name, snapshot_error);
        if (snapshot_error != ERROR_SUCCESS) {
            result.mapping = Failure(
                ManualMapError::ProcessControlFailure, snapshot_error,
                "existing target processes could not be inspected before launch");
            return result;
        }

        const auto discovery_timeout = std::clamp<std::int64_t>(
            options.target_timeout.count(), 1, std::chrono::minutes(10).count() * 60'000LL);
        PROCESS_INFORMATION created{};
        TaskLaunchSession task_session;
        constexpr DWORD incompatible_flags =
            DEBUG_PROCESS | DEBUG_ONLY_THIS_PROCESS | CREATE_SUSPENDED;
        if (stop.stop_requested()) return cancelled();
        const bool launched = LaunchProcessForCapture(
            launcher.c_str(), options.launcher_arguments, command_line,
            options.creation_flags & ~incompatible_flags,
            working_directory.c_str(), created, task_session,
            !options.manual_map.compatibility_mode,
            launch_environment.empty() ? nullptr : launch_environment.data());
        if (!launched) {
            const DWORD launch_error = GetLastError();
            result.mapping = Failure(
                ManualMapError::ProcessLaunchFailure, launch_error,
                "launch executable could not be started for target capture");
            return result;
        }

        Handle launcher_process(created.hProcess);
        Handle launcher_thread(created.hThread);

        // Capture belongs to the controller Worker, so its shutdown token reaches
        // the wait directly instead of being hidden behind another thread's join.
        const auto discovery_deadline = std::chrono::steady_clock::now() +
            std::chrono::milliseconds(discovery_timeout);
        auto captured = CaptureTargetByFastPolling(
            requested_target, existing_targets, discovery_deadline, stop);
        if (stop.stop_requested()) return cancelled();
        Handle target_process = std::move(captured.process);
        Handle target_cleanup;
        AttachableProcess target;
        result.process_id = captured.process_id;

        if (!target_process) {
            result.mapping = Failure(
                captured.error == ERROR_ACCESS_DENIED
                    ? ManualMapError::AccessDenied
                    : captured.error == ERROR_TIMEOUT
                        ? ManualMapError::ProcessLaunchFailure
                        : ManualMapError::ProcessControlFailure,
                captured.error,
                captured.error == ERROR_ACCESS_DENIED
                    ? "new target process was detected after mapping access was filtered"
                    : captured.error == ERROR_TIMEOUT
                        ? "new target process did not become available before the timeout"
                        : "low-latency target capture failed");
            return result;
        }

        DWORD cleanup_error{};
        target_cleanup = OpenProcessWithAccess(
            captured.process_id, PROCESS_TERMINATE | SYNCHRONIZE, cleanup_error);
        target.process_id = captured.process_id;
        target.executable_path = captured.path;
        target.executable_name = captured.path.filename().wstring();
        DWORD inspection_error{};
        target.owned_by_current_user = SameUser(target_process.Get(), inspection_error);
        target.x64 = inspection_error == ERROR_SUCCESS &&
            IsX64Process(target_process.Get(), inspection_error);
        target.inspection_error = inspection_error;
        if (inspection_error != ERROR_SUCCESS ||
            !target.owned_by_current_user || !target.x64) {
            result.mapping = Failure(
                !target.owned_by_current_user
                    ? ManualMapError::DifferentUser
                    : ManualMapError::IncompatibleArchitecture,
                inspection_error != ERROR_SUCCESS ? inspection_error
                    : !target.owned_by_current_user ? ERROR_ACCESS_DENIED
                                                    : ERROR_BAD_EXE_FORMAT,
                "captured target process is not a compatible x64 process");
        }

        bool mapping_started{};
        if (result.mapping.error == ManualMapError::None) {
            const auto loader_timeout = std::clamp<std::int64_t>(
                options.loader_timeout.count(), 1,
                std::chrono::minutes(10).count() * 60'000LL);
            const auto loader_deadline = std::chrono::steady_clock::now() +
                std::chrono::milliseconds(loader_timeout);
            DWORD module_error = ERROR_NOT_READY;
            bool loader_ready{};
            do {
                if (stop.stop_requested()) return cancelled();
                auto modules = SnapshotModules(target_process.Get(), module_error);
                loader_ready = module_error == ERROR_SUCCESS &&
                    modules.contains(Fold(target.executable_name)) &&
                    modules.contains(L"ntdll.dll") &&
                    modules.contains(L"kernel32.dll");
                if (module_error != ERROR_SUCCESS &&
                    module_error != ERROR_NOT_READY &&
                    module_error != ERROR_PARTIAL_COPY &&
                    module_error != ERROR_BAD_LENGTH) {
                    break;
                }
                if (!loader_ready) Sleep(1);
            } while (!loader_ready &&
                std::chrono::steady_clock::now() < loader_deadline);
            if (stop.stop_requested()) return cancelled();
            if (!loader_ready) {
                result.mapping = Failure(
                    ManualMapError::DependencyFailure,
                    module_error == ERROR_SUCCESS ? ERROR_TIMEOUT : module_error,
                    "target process loader did not initialize before the timeout; the target "
                    "was left running because mapping had not started");
            } else {
                ManualMapOptions mapping_options = options.manual_map;
                mapping_options.process_id = target.process_id;
                mapping_started = true;
                result.mapping = ManualMapRuntimeCoreWithHandle(
                    mapping_options, target, target_process);
            }
        }

        if (!result.mapping.Ok() && mapping_started) {
            if (target_cleanup) {
                static_cast<void>(TerminateProcess(
                    target_cleanup.Get(), ERROR_PROCESS_ABORTED));
                static_cast<void>(WaitForSingleObject(target_cleanup.Get(), 5000));
            }
        }
        return result;
    } catch (...) {
        result.mapping = Failure(
            ManualMapError::ProcessLaunchFailure, ERROR_UNHANDLED_EXCEPTION,
            "official launcher target capture raised an unexpected exception");
        return result;
    }
}

}
ABC_NAMESPACE_END
