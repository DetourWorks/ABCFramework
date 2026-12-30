#pragma once
#include <abc/ue/assets.hpp>
#include <abc/ue4/symbol_resolver.hpp>

ABC_NAMESPACE_BEGIN
namespace ue4 {
inline constexpr std::string_view kUe4AssetsFeature = ue::kUe4Traits.assets_feature;
inline constexpr std::string_view kUe4AssetsValidator = ue::kUe4Traits.assets_validator;
inline constexpr std::string_view kUe4DerivedClassesSymbol = ue::kUe4Traits.derived_classes_symbol;
inline constexpr std::string_view kUe4MemoryFreeSymbol = ue::kUe4Traits.memory_free_symbol;

using Ue4AssetArray = ue::UeAssetArray;
using Ue4AssetName = ue::UeAssetName;
using Ue4AssetNamePool = ue::UeAssetNamePool;
using Ue4AssetPath = ue::UeAssetPath;
using Ue4AssetRegistryBinding = ue::UeAssetRegistryBinding;
using Ue4AssetSet = ue::UeAssetSet;
using Ue4AssetSetElement = ue::UeAssetSetElement;

inline std::string ReadUe4AssetName(const Ue4AssetNamePool& pool, const SymbolMemory& memory, Ue4AssetName name) {
    return ue::ReadUeAssetName(pool, memory, name);
}
inline std::optional<std::string> ReadUe4AssetString(const Ue4AssetArray& string, const SymbolMemory& memory) {
    return ue::ReadUeAssetString(string, memory);
}
inline void RegisterUe4AssetsValidator(FeatureLayoutValidatorRegistry& validators) {
    ue::RegisterUeAssetsValidator(validators, ue::kUe4Traits);
}
inline bool QueryUe4DerivedClasses(const Ue4AssetRegistryBinding& binding, const SymbolMemory& memory,
                                   std::vector<Ue4AssetPath>& paths) {
    return ue::QueryUeDerivedClasses(binding, memory, paths);
}
inline bool ReadUe4AssetSet(const Ue4AssetSet& set, const SymbolMemory& memory,
                            std::vector<Ue4AssetPath>& paths) {
    return ue::ReadUeAssetSet(set, memory, paths);
}
inline void FreeUe4AssetMemory(std::uintptr_t function, std::uintptr_t allocation) noexcept {
    ue::FreeUeAssetMemory(function, allocation);
}
inline void FreeUe4AssetStrings(std::uintptr_t function, const Ue4AssetArray& strings,
                                std::int32_t first, const SymbolMemory& memory) noexcept {
    ue::FreeUeAssetStrings(function, strings, first, memory);
}
}  // namespace ue4
ABC_NAMESPACE_END
