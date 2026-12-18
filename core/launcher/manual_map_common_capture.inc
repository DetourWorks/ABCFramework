constinit std::atomic<FARPROC> g_query_system_information{nullptr};
constinit std::atomic<FARPROC> g_query_object{nullptr};

class ScopedCaptureThreadPriority final {
public:
    ScopedCaptureThreadPriority() noexcept
        : previous_(GetThreadPriority(GetCurrentThread())),
          applied_(SetThreadPriority(
              GetCurrentThread(), THREAD_PRIORITY_HIGHEST) != FALSE) {}

    ~ScopedCaptureThreadPriority() {
        if (applied_ && previous_ != THREAD_PRIORITY_ERROR_RETURN) {
            static_cast<void>(SetThreadPriority(GetCurrentThread(), previous_));
        }
    }

private:
    int previous_{THREAD_PRIORITY_ERROR_RETURN};
    bool applied_{};
};

struct FastTargetCaptureResult final {
    Handle process;
    std::filesystem::path path;
    DWORD process_id{};
    DWORD error{ERROR_NOT_READY};
};

bool QueryMatchingProcessIds(
    std::wstring_view requested_name,
    std::vector<std::byte>& buffer,
    std::vector<DWORD>& process_ids,
    DWORD& error) {
    using NtQuerySystemInformationFn = NTSTATUS(NTAPI*)(
        SYSTEM_INFORMATION_CLASS, PVOID, ULONG, PULONG);
    auto procedure = g_query_system_information.load(std::memory_order_relaxed);
    if (!procedure) {
        procedure = GetProcAddress(GetModuleHandleW(L"ntdll.dll"), "NtQuerySystemInformation");
        g_query_system_information.store(procedure, std::memory_order_relaxed);
    }
    const auto query = reinterpret_cast<NtQuerySystemInformationFn>(procedure);
    if (query == nullptr) {
        error = ERROR_PROC_NOT_FOUND;
        return false;
    }

    constexpr NTSTATUS kStatusInfoLengthMismatch =
        static_cast<NTSTATUS>(0xC0000004UL);
    ULONG returned{};
    NTSTATUS status{};
    for (;;) {
        status = query(
            SystemProcessInformation, buffer.data(),
            static_cast<ULONG>(buffer.size()), &returned);
        if (status != kStatusInfoLengthMismatch) break;
        const std::size_t next_size = returned > buffer.size()
            ? static_cast<std::size_t>(returned) + 64 * 1024
            : buffer.size() * 2;
        if (next_size > 32 * 1024 * 1024) {
            error = ERROR_NOT_ENOUGH_MEMORY;
            return false;
        }
        buffer.resize(next_size);
    }
    if (status < 0) {
        error = NtStatusToWin32(status);
        return false;
    }

    process_ids.clear();
    const std::size_t available = returned == 0
        ? buffer.size() : static_cast<std::size_t>(returned);
    std::size_t offset{};
    while (offset + sizeof(SYSTEM_PROCESS_INFORMATION) <= available) {
        const auto* process = reinterpret_cast<const SYSTEM_PROCESS_INFORMATION*>(
            buffer.data() + offset);
        const std::size_t name_length =
            static_cast<std::size_t>(process->ImageName.Length) / sizeof(wchar_t);
        if (process->ImageName.Buffer != nullptr &&
            name_length == requested_name.size() &&
            _wcsnicmp(
                process->ImageName.Buffer, requested_name.data(), name_length) == 0) {
            const auto process_id = static_cast<DWORD>(
                reinterpret_cast<std::uintptr_t>(process->UniqueProcessId));
            if (process_id != 0) process_ids.push_back(process_id);
        }
        if (process->NextEntryOffset == 0) break;
        if (process->NextEntryOffset < sizeof(*process) ||
            process->NextEntryOffset > available - offset) {
            error = ERROR_BAD_LENGTH;
            return false;
        }
        offset += process->NextEntryOffset;
    }
    error = ERROR_SUCCESS;
    return true;
}

bool QueryGrantedAccess(HANDLE handle, ACCESS_MASK& access, DWORD& error) noexcept {
    using NtQueryObjectFn = NTSTATUS(NTAPI*)(
        HANDLE, OBJECT_INFORMATION_CLASS, PVOID, ULONG, PULONG);
    auto procedure = g_query_object.load(std::memory_order_relaxed);
    if (!procedure) {
        procedure = GetProcAddress(GetModuleHandleW(L"ntdll.dll"), "NtQueryObject");
        g_query_object.store(procedure, std::memory_order_relaxed);
    }
    const auto query = reinterpret_cast<NtQueryObjectFn>(procedure);
    if (query == nullptr) {
        error = ERROR_PROC_NOT_FOUND;
        return false;
    }

    PUBLIC_OBJECT_BASIC_INFORMATION basic{};
    const NTSTATUS status = query(
        handle, ObjectBasicInformation, &basic, sizeof(basic), nullptr);
    if (status < 0) {
        error = NtStatusToWin32(status);
        return false;
    }
    access = basic.GrantedAccess;
    error = ERROR_SUCCESS;
    return true;
}

FastTargetCaptureResult CaptureTargetByFastPolling(
    std::wstring_view requested_target,
    const std::set<DWORD>& existing_targets,
    std::chrono::steady_clock::time_point deadline,
    std::stop_token stop) {
    FastTargetCaptureResult result;
    result.error = ERROR_TIMEOUT;
    ScopedCaptureThreadPriority priority;
    std::vector<std::byte> buffer(1024 * 1024);
    std::vector<DWORD> process_ids;
    process_ids.reserve(4);
    std::set<DWORD> rejected;

    while (!stop.stop_requested() &&
        std::chrono::steady_clock::now() < deadline) {
        DWORD query_error{};
        if (!QueryMatchingProcessIds(
                requested_target, buffer, process_ids, query_error)) {
            result.error = query_error;
            return result;
        }

        for (const DWORD process_id : process_ids) {
            if (existing_targets.contains(process_id) || rejected.contains(process_id)) {
                continue;
            }

            DWORD open_error{};
            Handle candidate = OpenProcessWithAccess(
                process_id, kAttachProcessAccess, open_error);
            if (!candidate) {
                result.process_id = process_id;
                result.error = open_error;
                return result;
            }

            ACCESS_MASK granted_access{};
            DWORD access_error{};
            if (!QueryGrantedAccess(candidate.Get(), granted_access, access_error) ||
                (granted_access & kAttachProcessAccess) != kAttachProcessAccess) {
                result.process_id = process_id;
                result.error = access_error == ERROR_SUCCESS
                    ? ERROR_ACCESS_DENIED : access_error;
                return result;
            }

            DWORD inspection_error{};
            const auto path = ProcessPath(candidate.Get(), inspection_error);
            if (inspection_error != ERROR_SUCCESS ||
                Fold(path.filename().wstring()) != requested_target) {
                rejected.insert(process_id);
                continue;
            }

            result.process = std::move(candidate);
            result.path = path;
            result.process_id = process_id;
            result.error = ERROR_SUCCESS;
            return result;
        }
        static_cast<void>(SwitchToThread());
    }
    if (stop.stop_requested()) result.error = ERROR_CANCELLED;
    return result;
}

RemoteModuleMap SnapshotModules(HANDLE process, DWORD& error) {
    RemoteModuleMap result;
    using NtQueryInformationProcessFn = NTSTATUS(NTAPI*)(
        HANDLE, PROCESSINFOCLASS, PVOID, ULONG, PULONG);
    const auto query = reinterpret_cast<NtQueryInformationProcessFn>(
        GetProcAddress(GetModuleHandleW(L"ntdll.dll"), "NtQueryInformationProcess"));
    if (query == nullptr) {
        error = ERROR_PROC_NOT_FOUND;
        return result;
    }

    PROCESS_BASIC_INFORMATION basic{};
    const NTSTATUS query_status = query(
        process, ProcessBasicInformation, &basic, sizeof(basic), nullptr);
    if (query_status < 0) {
        using RtlNtStatusToDosErrorFn = ULONG(WINAPI*)(NTSTATUS);
        const auto convert = reinterpret_cast<RtlNtStatusToDosErrorFn>(
            GetProcAddress(GetModuleHandleW(L"ntdll.dll"), "RtlNtStatusToDosError"));
        error = convert != nullptr ? convert(query_status) : ERROR_GEN_FAILURE;
        return result;
    }

    auto read = [process](const void* remote, void* local, std::size_t size) {
        SIZE_T bytes_read{};
        return remote != nullptr &&
            ReadProcessMemory(process, remote, local, size, &bytes_read) != FALSE &&
            bytes_read == size;
    };
    PEB peb{};
    if (!read(basic.PebBaseAddress, &peb, sizeof(peb))) {
        error = GetLastError();
        return result;
    }
    if (peb.Ldr == nullptr) {
        error = ERROR_NOT_READY;
        return result;
    }

    PEB_LDR_DATA loader{};
    if (!read(peb.Ldr, &loader, sizeof(loader))) {
        error = GetLastError();
        return result;
    }
    const auto list_head = reinterpret_cast<std::uintptr_t>(peb.Ldr) +
        offsetof(PEB_LDR_DATA, InMemoryOrderModuleList);
    auto link = reinterpret_cast<std::uintptr_t>(
        loader.InMemoryOrderModuleList.Flink);
    std::set<std::uintptr_t> visited;
    constexpr std::size_t kMaximumLoaderModules = 1024;
    while (link != list_head) {
        if (link == 0 || visited.size() >= kMaximumLoaderModules ||
            !visited.insert(link).second ||
            link < offsetof(LDR_DATA_TABLE_ENTRY, InMemoryOrderLinks)) {
            error = ERROR_BAD_LENGTH;
            return {};
        }

        LDR_DATA_TABLE_ENTRY entry{};
        const auto entry_address = link -
            offsetof(LDR_DATA_TABLE_ENTRY, InMemoryOrderLinks);
        if (!read(
                reinterpret_cast<const void*>(entry_address),
                &entry, sizeof(entry))) {
            error = GetLastError();
            return {};
        }
        if (entry.DllBase != nullptr && entry.FullDllName.Buffer != nullptr &&
            entry.FullDllName.Length != 0 &&
            entry.FullDllName.Length % sizeof(wchar_t) == 0 &&
            entry.FullDllName.Length <= 32766 * sizeof(wchar_t)) {
            std::wstring path(
                entry.FullDllName.Length / sizeof(wchar_t), L'\0');
            if (!read(
                    entry.FullDllName.Buffer, path.data(),
                    entry.FullDllName.Length)) {
                error = GetLastError();
                return {};
            }
            const std::filesystem::path module_path(path);
            result.emplace(
                Fold(module_path.filename().wstring()),
                RemoteModule{
                    reinterpret_cast<std::uintptr_t>(entry.DllBase),
                    module_path});
        }
        link = reinterpret_cast<std::uintptr_t>(entry.InMemoryOrderLinks.Flink);
    }
    if (result.empty()) {
        error = ERROR_NOT_READY;
        return result;
    }
    error = ERROR_SUCCESS;
    return result;
}
