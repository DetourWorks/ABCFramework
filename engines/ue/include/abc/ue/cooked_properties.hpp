#pragma once
#include <abc/brand_config.hpp>

#include <abc/ue/symbol_resolver.hpp>
#include <abc/ue/traits.hpp>

#include <cstdint>
#include <functional>
#include <map>
#include <memory>
#include <span>
#include <string>
#include <vector>

ABC_NAMESPACE_BEGIN
namespace ue {

struct UeCookedType {
    std::string kind;
    std::string structure;
    std::uint32_t enum_size{};
    std::vector<UeCookedType> inner;
    bool operator==(const UeCookedType&) const = default;
};

struct UeCookedProperty {
    std::string name;
    std::uint32_t array_index{};
    UeCookedType type;
    bool operator==(const UeCookedProperty&) const = default;
};

struct UeCookedStruct {
    bool native_serializer{};
    std::vector<UeCookedProperty> properties;
};
using UeCookedSchemas = std::map<std::string, UeCookedStruct, std::less<>>;

// Native reflected metadata is immutable after registration. The caller looks
// up the native root on Game; this copies its metadata on Worker without retaining
// any engine pointers. Every memory layout comes from the active Profile.
UeCookedSchemas SnapshotUeCookedSchemas(const BuildProfile& profile,
    const SymbolMemory& memory, std::uintptr_t root,
    const std::function<std::string(std::uint32_t)>& resolve_name);

// Validate the original CDO stream and its null sparse-class-data reference
// against the current declarations. Never reinterpret or rewrite field indices.
bool ValidateUeCookedDefault(std::span<const std::uint8_t> bytes,
    std::span<const UeCookedProperty> properties, const UeCookedSchemas& schemas,
    std::size_t name_count, std::size_t import_count, std::size_t export_count,
    UeVectorPrecision vector_precision = UeVectorPrecision::Float64);

} // namespace ue
ABC_NAMESPACE_END
