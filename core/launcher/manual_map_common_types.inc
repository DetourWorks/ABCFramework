struct DelayImportDescriptor final {
    DWORD attributes{};
    DWORD name{};
    DWORD module_handle{};
    DWORD import_address_table{};
    DWORD import_name_table{};
    DWORD bound_import_address_table{};
    DWORD unload_import_address_table{};
    DWORD timestamp{};
};

struct ImportOverride final {
    std::string_view name;
    std::uint64_t address{};
    bool applied{};
};

struct ParsedImage final {
    std::vector<std::byte> mapped;
    std::filesystem::path source_path;
};

ManualMapResult Failure(
    ManualMapError error, DWORD win32_error, std::string message,
    DWORD runtime_error = ERROR_SUCCESS, std::uintptr_t remote_image = 0) {
    return {error, win32_error, runtime_error, remote_image, std::move(message)};
}

std::wstring Fold(std::wstring value) {
    std::transform(value.begin(), value.end(), value.begin(), [](wchar_t ch) {
        return static_cast<wchar_t>(std::towlower(ch));
    });
    return value;
}
