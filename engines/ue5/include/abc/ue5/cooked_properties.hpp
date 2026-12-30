#pragma once
#include <abc/ue/cooked_properties.hpp>
#include <abc/ue5/symbol_resolver.hpp>

ABC_NAMESPACE_BEGIN
namespace ue5 {
using Ue5CookedProperty = ue::UeCookedProperty;
using Ue5CookedSchemas = ue::UeCookedSchemas;
using Ue5CookedStruct = ue::UeCookedStruct;
using Ue5CookedType = ue::UeCookedType;

inline Ue5CookedSchemas SnapshotUe5CookedSchemas(
    const BuildProfile& profile, const SymbolMemory& memory, std::uintptr_t root,
    const std::function<std::string(std::uint32_t)>& resolve_name) {
    return ue::SnapshotUeCookedSchemas(profile, memory, root, resolve_name);
}

inline bool ValidateUe5CookedDefault(
    std::span<const std::uint8_t> bytes, std::span<const Ue5CookedProperty> properties,
    const Ue5CookedSchemas& schemas, std::size_t name_count, std::size_t import_count,
    std::size_t export_count) {
    return ue::ValidateUeCookedDefault(
        bytes, properties, schemas, name_count, import_count, export_count, ue::UeVectorPrecision::Float64);
}
}  // namespace ue5
ABC_NAMESPACE_END
