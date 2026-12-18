void StopLauncherProcess(const DWORD process_id) noexcept {
    DWORD open_error{};
    Handle process = OpenProcessWithAccess(
        process_id, PROCESS_TERMINATE | SYNCHRONIZE, open_error);
    if (!process) return;
    if (TerminateProcess(process.Get(), ERROR_PROCESS_ABORTED) == FALSE &&
        WaitForSingleObject(process.Get(), 0) != WAIT_OBJECT_0) {
        return;
    }
    // A process that was terminated is signalled; the wait only gives it time to leave before the
    // launcher starts a new one. A helper that outlasts the budget keeps its pid, which nothing here reads.
    static_cast<void>(WaitForSingleObject(process.Get(), 5000));
}

bool TerminateExistingLauncherProcesses(
    const std::filesystem::path& launcher_directory, DWORD& error) noexcept {
    DWORD snapshot_error{};
    const auto process_ids = SnapshotLauncherProcessIds(launcher_directory, snapshot_error);
    if (snapshot_error != ERROR_SUCCESS) {
        error = snapshot_error;
        return false;
    }
    // Best effort, deliberately: what survives the sweep is what the client protects, and the launch
    // below does not depend on it. A surviving launcher window is handed the session by the single
    // instance logic of the launcher that starts next, and the capture records the target processes that
    // exist after this call, so a stale helper can never be mistaken for the game.
    for (const DWORD process_id : process_ids) StopLauncherProcess(process_id);
    error = ERROR_SUCCESS;
    return true;
}

DWORD NtStatusToWin32(NTSTATUS status) noexcept {
    using RtlNtStatusToDosErrorFn = ULONG(WINAPI*)(NTSTATUS);
    const auto convert = reinterpret_cast<RtlNtStatusToDosErrorFn>(
        GetProcAddress(GetModuleHandleW(L"ntdll.dll"), "RtlNtStatusToDosError"));
    return convert != nullptr ? convert(status) : ERROR_GEN_FAILURE;
}
