std::filesystem::path LocalModulePath(HMODULE module) {
    if (module == nullptr) return {};
    std::wstring path(32768, L'\0');
    const DWORD length = GetModuleFileNameW(
        module, path.data(), static_cast<DWORD>(path.size()));
    if (length == 0 || length >= path.size()) return {};
    path.resize(length);
    return path;
}

std::wstring PathKey(const std::filesystem::path& path) {
    std::wstring value = path.lexically_normal().wstring();
    constexpr std::wstring_view extended_prefix{L"\\\\?\\"};
    constexpr std::wstring_view extended_unc_prefix{L"\\\\?\\UNC\\"};
    if (value.starts_with(extended_unc_prefix)) {
        value = L"\\\\" + value.substr(extended_unc_prefix.size());
    } else if (value.starts_with(extended_prefix)) {
        value.erase(0, extended_prefix.size());
    }
    return Fold(std::move(value));
}

RemoteModuleMap::const_iterator FindRemoteModule(
    const RemoteModuleMap& modules, const std::filesystem::path& requested) {
    const auto range = modules.equal_range(Fold(requested.filename().wstring()));
    if (range.first == range.second) return modules.end();
    if (!requested.has_parent_path()) return range.first;
    const std::wstring requested_key = PathKey(requested);
    const auto found = std::find_if(range.first, range.second, [&requested_key](const auto& entry) {
        return PathKey(entry.second.path) == requested_key;
    });
    return found == range.second ? modules.end() : found;
}

std::optional<std::pair<HMODULE, std::filesystem::path>> OwningModule(FARPROC procedure) {
    HMODULE owner{};
    if (procedure == nullptr || GetModuleHandleExW(
            GET_MODULE_HANDLE_EX_FLAG_FROM_ADDRESS |
                GET_MODULE_HANDLE_EX_FLAG_UNCHANGED_REFCOUNT,
            reinterpret_cast<LPCWSTR>(procedure), &owner) == FALSE) {
        return std::nullopt;
    }
    std::wstring path(32768, L'\0');
    const DWORD length = GetModuleFileNameW(owner, path.data(), static_cast<DWORD>(path.size()));
    if (length == 0 || length >= path.size()) return std::nullopt;
    path.resize(length);
    return std::pair(owner, std::filesystem::path(path));
}

std::optional<std::uintptr_t> RemoteAddressForLocalProcedure(
    FARPROC procedure, const RemoteModuleMap& modules) {
    const auto owner = OwningModule(procedure);
    if (!owner) return std::nullopt;
    const auto found = FindRemoteModule(modules, owner->second);
    if (found == modules.end()) return std::nullopt;
    return found->second.base +
        (reinterpret_cast<std::uintptr_t>(procedure) -
         reinterpret_cast<std::uintptr_t>(owner->first));
}
