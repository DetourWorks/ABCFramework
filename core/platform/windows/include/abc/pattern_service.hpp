#pragma once

#include <abc/brand_config.hpp>

#include <abc/module_memory_service.hpp>


#include <cstddef>
#include <cstdint>
#include <memory>
#include <span>
#include <string_view>
#include <vector>

ABC_NAMESPACE_BEGIN

class PatternService final {
public:
    explicit PatternService(std::shared_ptr<const ModuleMemoryService> memory);

    [[nodiscard]] mem::Pattern Parse(std::string_view text) const;
    [[nodiscard]] std::vector<std::uintptr_t> ScanSection(
        const mem::ModuleInfo& module,
        std::string_view section_name,
        const mem::Pattern& pattern,
        std::size_t limit) const;
    [[nodiscard]] std::vector<std::uintptr_t> ScanSection(
        const mem::SectionInfo& section,
        const mem::Pattern& pattern,
        std::size_t limit) const;
    [[nodiscard]] std::vector<std::vector<std::uintptr_t>> ScanSectionBatch(
        const mem::SectionInfo& section,
        std::span<const mem::Pattern> patterns,
        std::size_t limit) const;
    [[nodiscard]] std::shared_ptr<const ModuleMemoryService> Memory() const noexcept;

private:
    std::shared_ptr<const ModuleMemoryService> memory_;
};

struct CoreMemoryServices final {
    std::shared_ptr<const ModuleMemoryService> memory;
    std::shared_ptr<const PatternService> patterns;
};

[[nodiscard]] CoreMemoryServices CreateCoreMemoryServices();
[[nodiscard]] CoreMemoryServices NormalizeCoreMemoryServices(
    CoreMemoryServices memory_services);

ABC_NAMESPACE_END
