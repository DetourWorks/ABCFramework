#include <abc/module_memory_service.hpp>

ABC_NAMESPACE_BEGIN

std::vector<mem::ModuleInfo> ModuleMemoryService::EnumerateModules() const {
    return mem::EnumerateModules();
}

std::optional<mem::ModuleInfo> ModuleMemoryService::FindModule(
    std::wstring_view name) const {
    return mem::FindModule(name);
}

std::vector<mem::SectionInfo> ModuleMemoryService::EnumerateSections(
    const mem::ModuleInfo& module) const {
    return mem::EnumerateSections(module);
}

std::vector<mem::RegionInfo> ModuleMemoryService::EnumerateRegions(
    const mem::ModuleInfo& module) const {
    return mem::EnumerateRegions(module);
}

std::vector<mem::RegionInfo> ModuleMemoryService::EnumerateProcessRegions() const {
    return mem::EnumerateProcessRegions();
}

std::vector<std::uintptr_t> ModuleMemoryService::ScanSection(
    const mem::ModuleInfo& module,
    std::string_view section_name,
    const mem::Pattern& pattern,
    std::size_t limit) const {
    return mem::ScanSection(module, section_name, pattern, limit);
}

std::vector<std::uintptr_t> ModuleMemoryService::ScanSection(
    const mem::SectionInfo& section,
    const mem::Pattern& pattern,
    std::size_t limit) const {
    return mem::ScanSection(section, pattern, limit);
}

std::vector<std::vector<std::uintptr_t>> ModuleMemoryService::ScanSectionBatch(
    const mem::SectionInfo& section,
    std::span<const mem::Pattern> patterns,
    std::size_t limit) const {
    return mem::ScanSectionBatch(section, patterns, limit);
}

std::optional<std::uintptr_t> ModuleMemoryService::ResolveRipRelative(
    std::uintptr_t instruction,
    std::size_t displacement_offset,
    std::size_t instruction_size,
    std::ptrdiff_t addend) const {
    return mem::ResolveRipRelative(
        instruction, displacement_offset, instruction_size, addend);
}

std::optional<std::vector<std::uint8_t>> ModuleMemoryService::ReadMemory(
    std::uintptr_t address, std::size_t size) const {
    return mem::ReadMemory(address, size);
}

bool ModuleMemoryService::ReadMemoryInto(
    std::uintptr_t address, void* destination, std::size_t size) const {
    return mem::ReadMemoryInto(address, destination, size);
}

bool ModuleMemoryService::WriteMemory(
    std::uintptr_t address, const void* source, std::size_t size) const {
    return mem::WriteMemory(address, source, size);
}

bool ModuleMemoryService::PatchMemory(
    std::uintptr_t address, const void* source, std::size_t size) const {
    return mem::PatchMemory(address, source, size);
}

bool ModuleMemoryService::ProtectMemory(
    std::uintptr_t address,
    std::size_t size,
    DWORD protection,
    DWORD& previous) const {
    return mem::ProtectMemory(address, size, protection, previous);
}

void* ModuleMemoryService::AllocateMemory(std::size_t size, DWORD protection) const {
    return mem::AllocateMemory(size, protection);
}

bool ModuleMemoryService::FreeMemory(void* address) const {
    return mem::FreeMemory(address);
}

std::optional<std::uintptr_t> ModuleMemoryService::ResolvePointerChain(
    std::uintptr_t base,
    const std::ptrdiff_t* offsets,
    std::size_t count) const {
    return mem::ResolvePointerChain(base, offsets, count);
}

std::string ModuleMemoryService::ProtectionName(DWORD protection) const {
    return mem::ProtectionName(protection);
}

std::string ModuleMemoryService::StateName(DWORD state) const {
    return mem::StateName(state);
}

std::string ModuleMemoryService::TypeName(DWORD type) const {
    return mem::TypeName(type);
}

ABC_NAMESPACE_END
