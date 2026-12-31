#pragma once
#include <abc/brand_config.hpp>

#include <abc/ue/symbol_resolver.hpp>
#include <abc/ue/traits.hpp>

#include <array>
#include <functional>
#include <optional>
#include <string>
#include <vector>

ABC_NAMESPACE_BEGIN
namespace ue {

inline constexpr std::string_view kUeAssetsFeature = "ue5.assets";
inline constexpr std::string_view kUeAssetsValidator = "ue5-assets-abi-v1";
inline constexpr std::string_view kUeDerivedClassesSymbol = "ue5.AssetRegistry.GetDerivedClassNames";
inline constexpr std::string_view kUeMemoryFreeSymbol = "ue5.FMemory.Free";

// Native call ABI, checked against the active Profile before any invocation.
struct UeAssetName { std::uint32_t comparison{}, number{}; };
struct UeAssetPath { UeAssetName package, asset; };
struct UeAssetArray { std::uintptr_t data{}; std::int32_t count{}, capacity{}; };
struct UeAssetSet {
    UeAssetArray elements;
    std::array<std::uint32_t, 4> inline_flags{};
    std::uintptr_t heap_flags{};
    std::int32_t flag_count{}, flag_capacity{128};
    std::int32_t first_free{-1}, free_count{};
    std::uint64_t inline_hash{};
    std::uintptr_t heap_hash{};
    std::int32_t hash_size{}, padding{};
};
struct UeAssetSetElement { UeAssetPath path; std::int32_t hash_next{}, hash_index{}; };
static_assert(sizeof(UeAssetPath) == 16 && sizeof(UeAssetArray) == 16);
static_assert(sizeof(UeAssetSet) == 80 && sizeof(UeAssetSetElement) == 24);

struct UeAssetRegistryBinding {
    std::uintptr_t registry{}, get_derived{}, free_memory{};
    UeAssetPath base_class;
};

struct UeAssetNamePool {
    std::uintptr_t blocks{};
    std::uint32_t block_bits{}, stride{}, length_shift{};
};
std::string ReadUeAssetName(const UeAssetNamePool& pool, const SymbolMemory& memory,
                           UeAssetName name);
std::optional<std::string> ReadUeAssetString(const UeAssetArray& string, const SymbolMemory& memory);

void RegisterUeAssetsValidator(
    FeatureLayoutValidatorRegistry& validators,
    const UeGenerationTraits& traits = kUe5Traits);
// The native registry owns its synchronization. No UObject/ProcessEvent calls,
// adapter mutex or Game-thread wait is permitted inside this Worker operation.
bool QueryUeDerivedClasses(const UeAssetRegistryBinding& binding,
                           const SymbolMemory& memory,
                           std::vector<UeAssetPath>& paths);
bool ReadUeAssetSet(const UeAssetSet& set, const SymbolMemory& memory,
                    std::vector<UeAssetPath>& paths);
void FreeUeAssetMemory(std::uintptr_t function, std::uintptr_t allocation) noexcept;
void FreeUeAssetStrings(std::uintptr_t function, const UeAssetArray& strings,
                        std::int32_t first, const SymbolMemory& memory) noexcept;

} // namespace ue
ABC_NAMESPACE_END
