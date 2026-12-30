#pragma once
#include <abc/ue/assets.hpp>
#include <abc/ue5/symbol_resolver.hpp>

ABC_NAMESPACE_BEGIN
namespace ue5 {
inline constexpr std::string_view kUe5AssetsFeature = ue::kUe5Traits.assets_feature;
inline constexpr std::string_view kUe5AssetsValidator = ue::kUe5Traits.assets_validator;
inline constexpr std::string_view kUe5DerivedClassesSymbol = ue::kUe5Traits.derived_classes_symbol;
inline constexpr std::string_view kUe5MemoryFreeSymbol = ue::kUe5Traits.memory_free_symbol;

using Ue5AssetArray = ue::UeAssetArray;
using Ue5AssetName = ue::UeAssetName;
using Ue5AssetNamePool = ue::UeAssetNamePool;
using Ue5AssetPath = ue::UeAssetPath;
using Ue5AssetRegistryBinding = ue::UeAssetRegistryBinding;
using Ue5AssetSet = ue::UeAssetSet;
using Ue5AssetSetElement = ue::UeAssetSetElement;

inline std::string ReadUe5AssetName(const Ue5AssetNamePool& pool, const SymbolMemory& memory, Ue5AssetName name) {
    return ue::ReadUeAssetName(pool, memory, name);
}
inline std::optional<std::string> ReadUe5AssetString(const Ue5AssetArray& string, const SymbolMemory& memory) {
    return ue::ReadUeAssetString(string, memory);
}
inline void RegisterUe5AssetsValidator(FeatureLayoutValidatorRegistry& validators) {
    ue::RegisterUeAssetsValidator(validators, ue::kUe5Traits);
}
inline bool QueryUe5DerivedClasses(const Ue5AssetRegistryBinding& binding, const SymbolMemory& memory,
                                   std::vector<Ue5AssetPath>& paths) {
    return ue::QueryUeDerivedClasses(binding, memory, paths);
}
inline bool ReadUe5AssetSet(const Ue5AssetSet& set, const SymbolMemory& memory,
                            std::vector<Ue5AssetPath>& paths) {
    return ue::ReadUeAssetSet(set, memory, paths);
}
inline void FreeUe5AssetMemory(std::uintptr_t function, std::uintptr_t allocation) noexcept {
    ue::FreeUeAssetMemory(function, allocation);
}
inline void FreeUe5AssetStrings(std::uintptr_t function, const Ue5AssetArray& strings,
                                std::int32_t first, const SymbolMemory& memory) noexcept {
    ue::FreeUeAssetStrings(function, strings, first, memory);
}
}  // namespace ue5
ABC_NAMESPACE_END
