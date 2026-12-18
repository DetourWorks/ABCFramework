std::optional<DWORD> ExportRva(
    const std::vector<std::byte>& image, std::string_view requested) {
    const auto* headers = Headers(image);
    if (headers == nullptr) return std::nullopt;
    const auto& data = headers->OptionalHeader.DataDirectory[IMAGE_DIRECTORY_ENTRY_EXPORT];
    const auto* exports = Rva<IMAGE_EXPORT_DIRECTORY>(image, data.VirtualAddress);
    if (data.VirtualAddress == 0 || exports == nullptr) return std::nullopt;
    const auto* names = Rva<DWORD>(image, exports->AddressOfNames, exports->NumberOfNames);
    const auto* ordinals = Rva<WORD>(image, exports->AddressOfNameOrdinals, exports->NumberOfNames);
    const auto* functions = Rva<DWORD>(image, exports->AddressOfFunctions, exports->NumberOfFunctions);
    if (names == nullptr || ordinals == nullptr || functions == nullptr) return std::nullopt;
    for (DWORD index = 0; index < exports->NumberOfNames; ++index) {
        const char* name = Rva<char>(image, names[index]);
        if (name == nullptr || std::memchr(name, '\0', image.size() - names[index]) == nullptr) {
            return std::nullopt;
        }
        if (requested == name) {
            const WORD ordinal = ordinals[index];
            if (ordinal >= exports->NumberOfFunctions) return std::nullopt;
            const DWORD result = functions[ordinal];
            if (result >= data.VirtualAddress && result < data.VirtualAddress + data.Size) {
                return std::nullopt;
            }
            return result;
        }
    }
    return std::nullopt;
}

DWORD SectionProtection(DWORD characteristics) noexcept {
    const bool execute = (characteristics & IMAGE_SCN_MEM_EXECUTE) != 0;
    const bool read = (characteristics & IMAGE_SCN_MEM_READ) != 0;
    const bool write = (characteristics & IMAGE_SCN_MEM_WRITE) != 0;
    if (execute) {
        if (write) return PAGE_EXECUTE_READWRITE;
        return read ? PAGE_EXECUTE_READ : PAGE_EXECUTE;
    }
    if (write) return PAGE_READWRITE;
    return read ? PAGE_READONLY : PAGE_NOACCESS;
}

bool ProtectImage(HANDLE process, void* remote, std::vector<std::byte>& image) {
    auto* headers = Headers(image);
    if (headers == nullptr) return false;
    DWORD previous{};
    if (VirtualProtectEx(
            process, remote, image.size(), PAGE_NOACCESS, &previous) == FALSE) {
        return false;
    }
    if (VirtualProtectEx(
            process, remote, headers->OptionalHeader.SizeOfHeaders,
            PAGE_READONLY, &previous) == FALSE) {
        return false;
    }
    const auto* sections = IMAGE_FIRST_SECTION(headers);
    for (WORD index = 0; index < headers->FileHeader.NumberOfSections; ++index) {
        const auto& section = sections[index];
        const SIZE_T size = (std::max)(section.Misc.VirtualSize, section.SizeOfRawData);
        if (size == 0) continue;
        if (VirtualProtectEx(
                process,
                static_cast<std::byte*>(remote) + section.VirtualAddress,
                size, SectionProtection(section.Characteristics), &previous) == FALSE) {
            return false;
        }
    }
    return FlushInstructionCache(process, remote, image.size()) != FALSE;
}
