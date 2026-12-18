std::mutex g_debug_privilege_mutex;

class Handle final {
public:
    Handle() = default;
    explicit Handle(HANDLE value) noexcept : value_(value) {}
    ~Handle() { Reset(); }
    Handle(const Handle&) = delete;
    Handle& operator=(const Handle&) = delete;
    Handle(Handle&& other) noexcept : value_(std::exchange(other.value_, nullptr)) {}
    Handle& operator=(Handle&& other) noexcept {
        if (this != &other) {
            Reset();
            value_ = std::exchange(other.value_, nullptr);
        }
        return *this;
    }
    [[nodiscard]] HANDLE Get() const noexcept { return value_; }
    [[nodiscard]] explicit operator bool() const noexcept {
        return value_ != nullptr && value_ != INVALID_HANDLE_VALUE;
    }
    void Reset(HANDLE value = nullptr) noexcept {
        if (*this) CloseHandle(value_);
        value_ = value;
    }
private:
    HANDLE value_{};
};

class ScopedPrivilege final {
public:
    ScopedPrivilege() = default;
    ~ScopedPrivilege() {
        if (enabled_) {
            AdjustTokenPrivileges(
                token_.Get(), FALSE, &previous_, 0, nullptr, nullptr);
        }
    }
    ScopedPrivilege(const ScopedPrivilege&) = delete;
    ScopedPrivilege& operator=(const ScopedPrivilege&) = delete;

    [[nodiscard]] bool Enable(const wchar_t* name, DWORD& error) noexcept {
        HANDLE token{};
        if (OpenProcessToken(
                GetCurrentProcess(), TOKEN_ADJUST_PRIVILEGES | TOKEN_QUERY, &token) == FALSE) {
            error = GetLastError();
            return false;
        }
        token_.Reset(token);

        LUID identifier{};
        if (LookupPrivilegeValueW(nullptr, name, &identifier) == FALSE) {
            error = GetLastError();
            return false;
        }
        TOKEN_PRIVILEGES requested{};
        requested.PrivilegeCount = 1;
        requested.Privileges[0].Luid = identifier;
        requested.Privileges[0].Attributes = SE_PRIVILEGE_ENABLED;
        DWORD previous_size = sizeof(previous_);
        SetLastError(ERROR_SUCCESS);
        if (AdjustTokenPrivileges(
                token_.Get(), FALSE, &requested, sizeof(previous_),
                &previous_, &previous_size) == FALSE) {
            error = GetLastError();
            return false;
        }
        error = GetLastError();
        if (error != ERROR_SUCCESS) return false;
        enabled_ = true;
        return true;
    }

private:
    Handle token_;
    TOKEN_PRIVILEGES previous_{};
    bool enabled_{};
};

Handle OpenProcessWithAccess(
    DWORD process_id, DWORD access, DWORD& error) noexcept {
    Handle process(OpenProcess(access, FALSE, process_id));
    if (process) {
        error = ERROR_SUCCESS;
        return process;
    }
    const DWORD initial_error = GetLastError();
    if (initial_error != ERROR_ACCESS_DENIED) {
        error = initial_error;
        return {};
    }

    std::scoped_lock privilege_lock(g_debug_privilege_mutex);
    ScopedPrivilege debug_privilege;
    DWORD privilege_error{};
    if (!debug_privilege.Enable(SE_DEBUG_NAME, privilege_error)) {
        error = initial_error;
        return {};
    }
    process.Reset(OpenProcess(access, FALSE, process_id));
    error = process ? ERROR_SUCCESS : GetLastError();
    return process;
}

Handle OpenProcessForAttach(DWORD process_id, DWORD& error) noexcept {
    return OpenProcessWithAccess(process_id, kAttachProcessAccess, error);
}

std::set<DWORD> SnapshotProcessIds(
    std::wstring_view executable_name, DWORD& error) noexcept {
    std::set<DWORD> result;
    Handle snapshot(CreateToolhelp32Snapshot(TH32CS_SNAPPROCESS, 0));
    if (!snapshot) {
        error = GetLastError();
        return result;
    }
    PROCESSENTRY32W entry{.dwSize = sizeof(entry)};
    if (Process32FirstW(snapshot.Get(), &entry) == FALSE) {
        error = GetLastError();
        if (error == ERROR_NO_MORE_FILES) error = ERROR_SUCCESS;
        return result;
    }
    const std::wstring requested(executable_name);
    do {
        if (_wcsicmp(entry.szExeFile, requested.c_str()) == 0) {
            result.insert(entry.th32ProcessID);
        }
        entry.dwSize = sizeof(entry);
    } while (Process32NextW(snapshot.Get(), &entry) != FALSE);
    error = GetLastError();
    if (error == ERROR_NO_MORE_FILES) error = ERROR_SUCCESS;
    return result;
}

class LocalModule final {
public:
    explicit LocalModule(HMODULE value = nullptr) noexcept : value_(value) {}
    ~LocalModule() { if (value_ != nullptr) FreeLibrary(value_); }
    LocalModule(const LocalModule&) = delete;
    LocalModule& operator=(const LocalModule&) = delete;
    LocalModule(LocalModule&& other) noexcept : value_(std::exchange(other.value_, nullptr)) {}
    LocalModule& operator=(LocalModule&& other) noexcept {
        if (this != &other) {
            if (value_ != nullptr) FreeLibrary(value_);
            value_ = std::exchange(other.value_, nullptr);
        }
        return *this;
    }
    [[nodiscard]] HMODULE Get() const noexcept { return value_; }
private:
    HMODULE value_{};
};

struct RemoteAllocation final {
    HANDLE process{};
    void* address{};
    std::size_t size{};
    bool retained{};

    RemoteAllocation() = default;
    RemoteAllocation(HANDLE owner, void* value, std::size_t bytes) noexcept
        : process(owner), address(value), size(bytes) {}
    ~RemoteAllocation() {
        if (!retained && process != nullptr && address != nullptr) {
            VirtualFreeEx(process, address, 0, MEM_RELEASE);
        }
    }
    RemoteAllocation(const RemoteAllocation&) = delete;
    RemoteAllocation& operator=(const RemoteAllocation&) = delete;
    RemoteAllocation(RemoteAllocation&& other) noexcept
        : process(std::exchange(other.process, nullptr)),
          address(std::exchange(other.address, nullptr)),
          size(std::exchange(other.size, 0)), retained(std::exchange(other.retained, false)) {}
    RemoteAllocation& operator=(RemoteAllocation&& other) noexcept {
        if (this != &other) {
            if (!retained && process != nullptr && address != nullptr) {
                VirtualFreeEx(process, address, 0, MEM_RELEASE);
            }
            process = std::exchange(other.process, nullptr);
            address = std::exchange(other.address, nullptr);
            size = std::exchange(other.size, 0);
            retained = std::exchange(other.retained, false);
        }
        return *this;
    }
};

struct RemoteModule final {
    std::uintptr_t base{};
    std::filesystem::path path;
};

using RemoteModuleMap = std::multimap<std::wstring, RemoteModule, std::less<>>;
