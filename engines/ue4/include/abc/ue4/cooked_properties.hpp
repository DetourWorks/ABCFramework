#pragma once
#include <abc/ue/cooked_properties.hpp>
#include <abc/ue4/symbol_resolver.hpp>

ABC_NAMESPACE_BEGIN
namespace ue4 {
using Ue4CookedProperty = ue::UeCookedProperty;
using Ue4CookedSchemas = ue::UeCookedSchemas;
using Ue4CookedStruct = ue::UeCookedStruct;
using Ue4CookedType = ue::UeCookedType;

inline Ue4CookedSchemas SnapshotUe4CookedSchemas(
    const BuildProfile& profile, const SymbolMemory& memory, std::uintptr_t root,
    const std::function<std::string(std::uint32_t)>& resolve_name) {
    return ue::SnapshotUeCookedSchemas(profile, memory, root, resolve_name);
}

inline bool ValidateUe4CookedDefault(
    std::span<const std::uint8_t> bytes, std::span<const Ue4CookedProperty> properties,
    const Ue4CookedSchemas& schemas, std::size_t name_count, std::size_t import_count,
    std::size_t export_count) {
    return ue::ValidateUeCookedDefault(
        bytes, properties, schemas, name_count, import_count, export_count, ue::UeVectorPrecision::Float32);
}
}  // namespace ue4
ABC_NAMESPACE_END
