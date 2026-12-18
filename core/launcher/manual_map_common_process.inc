bool SameUser(HANDLE process, DWORD& error) noexcept {
    Handle current_token;
    Handle target_token;
    HANDLE token{};
    if (OpenProcessToken(GetCurrentProcess(), TOKEN_QUERY, &token) == FALSE) {
        error = GetLastError();
        return false;
    }
    current_token.Reset(token);
    token = nullptr;
    if (OpenProcessToken(process, TOKEN_QUERY, &token) == FALSE) {
        error = GetLastError();
        return false;
    }
    target_token.Reset(token);

    auto token_user = [](HANDLE value, DWORD& failure) -> std::vector<std::byte> {
        DWORD size{};
        GetTokenInformation(value, TokenUser, nullptr, 0, &size);
        if (size == 0 || GetLastError() != ERROR_INSUFFICIENT_BUFFER) {
            failure = GetLastError();
            return {};
        }
        std::vector<std::byte> buffer(size);
        if (GetTokenInformation(value, TokenUser, buffer.data(), size, &size) == FALSE) {
            failure = GetLastError();
            return {};
        }
        return buffer;
    };
    auto current = token_user(current_token.Get(), error);
    if (current.empty()) return false;
    auto target = token_user(target_token.Get(), error);
    if (target.empty()) return false;
    error = ERROR_SUCCESS;
    return EqualSid(
        reinterpret_cast<TOKEN_USER*>(current.data())->User.Sid,
        reinterpret_cast<TOKEN_USER*>(target.data())->User.Sid) != FALSE;
}

bool IsX64Process(HANDLE process, DWORD& error) noexcept {
    using IsWow64Process2Fn = BOOL(WINAPI*)(HANDLE, USHORT*, USHORT*);
    const auto function = reinterpret_cast<IsWow64Process2Fn>(GetProcAddress(
        GetModuleHandleW(L"kernel32.dll"), "IsWow64Process2"));
    if (function != nullptr) {
        USHORT process_machine{};
        USHORT native_machine{};
        if (function(process, &process_machine, &native_machine) == FALSE) {
            error = GetLastError();
            return false;
        }
        error = ERROR_SUCCESS;
        return process_machine == IMAGE_FILE_MACHINE_UNKNOWN &&
            native_machine == IMAGE_FILE_MACHINE_AMD64;
    }
    BOOL wow64{};
    if (IsWow64Process(process, &wow64) == FALSE) {
        error = GetLastError();
        return false;
    }
    SYSTEM_INFO system{};
    GetNativeSystemInfo(&system);
    error = ERROR_SUCCESS;
    return wow64 == FALSE && system.wProcessorArchitecture == PROCESSOR_ARCHITECTURE_AMD64;
}

std::filesystem::path ProcessPath(HANDLE process, DWORD& error) {
    std::wstring path(32768, L'\0');
    DWORD size = static_cast<DWORD>(path.size());
    if (QueryFullProcessImageNameW(process, 0, path.data(), &size) == FALSE) {
        error = GetLastError();
        return {};
    }
    path.resize(size);
    error = ERROR_SUCCESS;
    return path;
}

bool PathsEqual(const std::filesystem::path& left, const std::filesystem::path& right) noexcept {
    try {
        return Fold(std::filesystem::absolute(left).lexically_normal().wstring()) ==
            Fold(std::filesystem::absolute(right).lexically_normal().wstring());
    } catch (...) {
        return false;
    }
}

bool PathIsWithin(
    const std::filesystem::path& candidate, const std::filesystem::path& root) noexcept {
    try {
        std::wstring candidate_value = Fold(
            std::filesystem::absolute(candidate).lexically_normal().wstring());
        std::wstring root_value = Fold(
            std::filesystem::absolute(root).lexically_normal().wstring());
        if (candidate_value.empty() || root_value.empty()) return false;
        if (candidate_value == root_value) return true;
        if (root_value.back() != L'\\') root_value.push_back(L'\\');
        return candidate_value.starts_with(root_value);
    } catch (...) {
        return false;
    }
}
