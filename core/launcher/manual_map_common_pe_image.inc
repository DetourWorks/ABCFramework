template <typename T>
T* Rva(std::vector<std::byte>& image, std::uint32_t rva, std::size_t count = 1) noexcept {
    if (count > std::numeric_limits<std::size_t>::max() / sizeof(T)) return nullptr;
    const std::size_t bytes = count * sizeof(T);
    if (rva > image.size() || bytes > image.size() - rva) return nullptr;
    return reinterpret_cast<T*>(image.data() + rva);
}

template <typename T>
const T* Rva(const std::vector<std::byte>& image, std::uint32_t rva, std::size_t count = 1) noexcept {
    if (count > std::numeric_limits<std::size_t>::max() / sizeof(T)) return nullptr;
    const std::size_t bytes = count * sizeof(T);
    if (rva > image.size() || bytes > image.size() - rva) return nullptr;
    return reinterpret_cast<const T*>(image.data() + rva);
}

IMAGE_NT_HEADERS64* Headers(std::vector<std::byte>& image) noexcept {
    if (image.size() < sizeof(IMAGE_DOS_HEADER)) return nullptr;
    auto* dos = reinterpret_cast<IMAGE_DOS_HEADER*>(image.data());
    if (dos->e_magic != IMAGE_DOS_SIGNATURE || dos->e_lfanew < 0 ||
        static_cast<std::size_t>(dos->e_lfanew) > image.size() - sizeof(IMAGE_NT_HEADERS64)) {
        return nullptr;
    }
    auto* headers = reinterpret_cast<IMAGE_NT_HEADERS64*>(image.data() + dos->e_lfanew);
    return headers->Signature == IMAGE_NT_SIGNATURE ? headers : nullptr;
}

const IMAGE_NT_HEADERS64* Headers(const std::vector<std::byte>& image) noexcept {
    return Headers(const_cast<std::vector<std::byte>&>(image));
}

std::optional<ParsedImage> ParseImage(
    const std::filesystem::path& path, std::string& failure) {
    std::error_code error;
    const auto size = std::filesystem::file_size(path, error);
    if (error || size < sizeof(IMAGE_DOS_HEADER) || size > 1024ULL * 1024ULL * 1024ULL) {
        failure = "core image is unavailable or has an invalid size";
        return std::nullopt;
    }
    std::vector<std::byte> file(static_cast<std::size_t>(size));
    std::ifstream input(path, std::ios::binary);
    input.read(reinterpret_cast<char*>(file.data()), static_cast<std::streamsize>(file.size()));
    if (!input) {
        failure = "core image could not be read";
        return std::nullopt;
    }
    auto* source_headers = Headers(file);
    if (source_headers == nullptr ||
        source_headers->FileHeader.Machine != IMAGE_FILE_MACHINE_AMD64 ||
        (source_headers->FileHeader.Characteristics & IMAGE_FILE_DLL) == 0 ||
        source_headers->OptionalHeader.Magic != IMAGE_NT_OPTIONAL_HDR64_MAGIC ||
        source_headers->FileHeader.NumberOfSections == 0 ||
        source_headers->FileHeader.NumberOfSections > 96 ||
        source_headers->OptionalHeader.SizeOfImage < source_headers->OptionalHeader.SizeOfHeaders ||
        source_headers->OptionalHeader.SizeOfImage > 1024ULL * 1024ULL * 1024ULL ||
        source_headers->OptionalHeader.SizeOfHeaders > file.size()) {
        failure = "core image is not a supported x64 DLL";
        return std::nullopt;
    }
    const auto* sections = IMAGE_FIRST_SECTION(source_headers);
    const auto section_table_end = reinterpret_cast<const std::byte*>(
        sections + source_headers->FileHeader.NumberOfSections);
    if (section_table_end > file.data() + file.size()) {
        failure = "core image section table is truncated";
        return std::nullopt;
    }

    ParsedImage result;
    result.source_path = std::filesystem::absolute(path);
    result.mapped.resize(source_headers->OptionalHeader.SizeOfImage);
    std::memcpy(
        result.mapped.data(), file.data(), source_headers->OptionalHeader.SizeOfHeaders);
    for (WORD index = 0; index < source_headers->FileHeader.NumberOfSections; ++index) {
        const auto& section = sections[index];
        const std::size_t virtual_size = (std::max)(
            static_cast<std::size_t>(section.Misc.VirtualSize),
            static_cast<std::size_t>(section.SizeOfRawData));
        if (section.VirtualAddress > result.mapped.size() ||
            virtual_size > result.mapped.size() - section.VirtualAddress ||
            section.PointerToRawData > file.size() ||
            section.SizeOfRawData > file.size() - section.PointerToRawData) {
            failure = "core image section is outside the file or virtual image";
            return std::nullopt;
        }
        if (section.SizeOfRawData != 0) {
            std::memcpy(
                result.mapped.data() + section.VirtualAddress,
                file.data() + section.PointerToRawData,
                section.SizeOfRawData);
        }
    }
    return result;
}

bool RelocateImage(
    std::vector<std::byte>& image, std::uintptr_t remote_base, std::string& failure) {
    auto* headers = Headers(image);
    if (headers == nullptr) return false;
    const std::int64_t delta = static_cast<std::int64_t>(
        remote_base - static_cast<std::uintptr_t>(headers->OptionalHeader.ImageBase));
    if (delta == 0) return true;
    const auto& directory = headers->OptionalHeader.DataDirectory[IMAGE_DIRECTORY_ENTRY_BASERELOC];
    if (directory.VirtualAddress == 0 || directory.Size < sizeof(IMAGE_BASE_RELOCATION)) {
        failure = "core image cannot be relocated";
        return false;
    }
    std::size_t consumed{};
    while (consumed < directory.Size) {
        auto* block = Rva<IMAGE_BASE_RELOCATION>(
            image, directory.VirtualAddress + static_cast<std::uint32_t>(consumed));
        if (block == nullptr || block->SizeOfBlock < sizeof(*block) ||
            block->SizeOfBlock > directory.Size - consumed) {
            failure = "core relocation directory is invalid";
            return false;
        }
        const std::size_t count =
            (block->SizeOfBlock - sizeof(*block)) / sizeof(WORD);
        auto* entries = reinterpret_cast<WORD*>(block + 1);
        for (std::size_t index = 0; index < count; ++index) {
            const WORD type = entries[index] >> 12;
            const WORD offset = entries[index] & 0x0fff;
            if (type == IMAGE_REL_BASED_ABSOLUTE) continue;
            if (type != IMAGE_REL_BASED_DIR64) {
                failure = "core image uses an unsupported relocation";
                return false;
            }
            auto* address = Rva<std::uint64_t>(image, block->VirtualAddress + offset);
            if (address == nullptr) {
                failure = "core relocation target is outside the image";
                return false;
            }
            *address = static_cast<std::uint64_t>(
                static_cast<std::int64_t>(*address) + delta);
        }
        consumed += block->SizeOfBlock;
    }
    headers->OptionalHeader.ImageBase = remote_base;
    return true;
}
