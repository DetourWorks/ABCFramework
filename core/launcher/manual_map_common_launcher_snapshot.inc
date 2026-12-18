std::set<DWORD> SnapshotLauncherProcessIds(
    const std::filesystem::path& launcher_directory, DWORD& error) noexcept {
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
    do {
        const bool known_launcher = launcher_policy::MatchesLauncherProcessName(
            entry.szExeFile, launcher_policy::kLauncherProcessNames,
            launcher_policy::kLauncherProcessPrefixes);
        if (known_launcher && entry.th32ProcessID != GetCurrentProcessId()) {
            DWORD open_error{};
            Handle process = OpenProcessWithAccess(
                entry.th32ProcessID, PROCESS_QUERY_LIMITED_INFORMATION, open_error);
            if (process) {
                DWORD path_error{};
                const auto path = ProcessPath(process.Get(), path_error);
                if (path_error == ERROR_SUCCESS &&
                    PathIsWithin(path.parent_path(), launcher_directory)) {
                    result.insert(entry.th32ProcessID);
                }
            }
        }
        entry.dwSize = sizeof(entry);
    } while (Process32NextW(snapshot.Get(), &entry) != FALSE);
    error = GetLastError();
    if (error == ERROR_NO_MORE_FILES) error = ERROR_SUCCESS;
    return result;
}
