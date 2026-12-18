#include <abc/pattern_service.hpp>

#include <stdexcept>
#include <utility>

ABC_NAMESPACE_BEGIN

PatternService::PatternService(std::shared_ptr<const ModuleMemoryService> memory)
    : memory_(std::move(memory)) {
    if (!memory_) throw std::invalid_argument("PatternService requires memory");
}

mem::Pattern PatternService::Parse(std::string_view text) const {
    return mem::Pattern::Parse(text);
}

std::vector<std::uintptr_t> PatternService::ScanSection(
    const mem::ModuleInfo& module,
    std::string_view section_name,
    const mem::Pattern& pattern,
    std::size_t limit) const {
    return memory_->ScanSection(module, section_name, pattern, limit);
}

std::vector<std::uintptr_t> PatternService::ScanSection(
    const mem::SectionInfo& section,
    const mem::Pattern& pattern,
    std::size_t limit) const {
    return memory_->ScanSection(section, pattern, limit);
}

std::vector<std::vector<std::uintptr_t>> PatternService::ScanSectionBatch(
    const mem::SectionInfo& section,
    std::span<const mem::Pattern> patterns,
    std::size_t limit) const {
    return memory_->ScanSectionBatch(section, patterns, limit);
}

std::shared_ptr<const ModuleMemoryService> PatternService::Memory() const noexcept {
    return memory_;
}

CoreMemoryServices CreateCoreMemoryServices() {
    auto memory = std::make_shared<const ModuleMemoryService>();
    auto pattern = std::make_shared<const PatternService>(memory);
    return {std::move(memory), std::move(pattern)};
}

CoreMemoryServices NormalizeCoreMemoryServices(CoreMemoryServices memory_services) {
    if (!memory_services.memory && !memory_services.patterns) {
        return CreateCoreMemoryServices();
    }
    if (!memory_services.memory || !memory_services.patterns) {
        throw std::invalid_argument("core memory service bundle is incomplete");
    }

    const auto pattern_memory = memory_services.patterns->Memory();
    if (pattern_memory.get() != memory_services.memory.get() ||
        pattern_memory.owner_before(memory_services.memory) ||
        memory_services.memory.owner_before(pattern_memory)) {
        throw std::invalid_argument("pattern service is bound to a different memory service");
    }
    return memory_services;
}

ABC_NAMESPACE_END
