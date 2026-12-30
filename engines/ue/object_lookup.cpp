#include <abc/ue/object_lookup.hpp>
#include <abc/pattern.hpp>

#include <Windows.h>

#include <algorithm>
#include <array>
#include <cstdint>
#include <cstring>
#include <vector>
#include <limits>
#include <string>

ABC_NAMESPACE_BEGIN
namespace ue {
namespace {

bool FeatureRequires(
    const BuildProfile& profile,
    const std::string_view feature,
    const std::string_view symbol) {
    const auto found = profile.features.find(std::string(feature));
    return found != profile.features.end() &&
        std::find(found->second.begin(), found->second.end(), std::string(symbol)) !=
            found->second.end();
}

bool Contains(
    const abc::mem::ModuleInfo& module,
    const std::uintptr_t address,
    const std::size_t size) noexcept {
    return address >= module.base && size <= module.size &&
        address - module.base <= module.size - size;
}

bool HasMatchingUnwindEntry(
    const abc::mem::ModuleInfo& module,
    const std::uintptr_t address) noexcept {
    if (!Contains(module, address, 1U)) return false;
    DWORD64 image_base{};
    const auto* const unwind = RtlLookupFunctionEntry(
        static_cast<DWORD64>(address), &image_base, nullptr);
    return unwind != nullptr && image_base == static_cast<DWORD64>(module.base) &&
        unwind->BeginAddress == address - module.base;
}

FeatureValidationResult ValidateStaticFindObjectAbi(
    const BuildProfile& profile,
    const std::string_view feature,
    const ProfileResolutionSnapshot& snapshot,
    const SymbolMemory& memory,
    const UeGenerationTraits& traits) {
    if (feature != traits.object_find_feature ||
        !FeatureRequires(profile, feature, traits.static_find_object_symbol)) {
        return {false, "profile does not declare the " + std::string(traits.label_upper) +
            " object-find capability"};
    }

    const auto* const wrapper = snapshot.FindSymbol(traits.static_find_object_symbol);
    if (wrapper == nullptr || !wrapper->Available()) {
        return {false, "StaticFindObject symbol is unavailable"};
    }
    const auto module = memory.FindModule(wrapper->module);
    if (!module) return {false, "profile module is unavailable"};
    if (!HasMatchingUnwindEntry(*module, wrapper->address)) {
        return {false, "StaticFindObject wrapper has no matching unwind entry"};
    }

    const auto* implementation = snapshot.FindSymbol(traits.static_find_object_impl_symbol);
    const auto call_offset = profile.layout.find("objectFind.implementationCallOffset");
    if (!FeatureRequires(profile, feature, traits.static_find_object_impl_symbol) ||
        implementation == nullptr || !implementation->Available() ||
        implementation->module != wrapper->module ||
        !HasMatchingUnwindEntry(*module, implementation->address) ||
        call_offset == profile.layout.end() || call_offset->second < 0 ||
        !Contains(*module, wrapper->address, sizeof(std::int32_t) + 1U) ||
        static_cast<std::uint64_t>(call_offset->second) >
            module->size - (wrapper->address - module->base) - 5U) {
        return {false, "StaticFindObject implementation evidence is unavailable"};
    }
    for (const auto* symbol : {wrapper, implementation}) {
        const auto declaration = profile.symbols.find(symbol->id);
        if (declaration == profile.symbols.end() ||
            declaration->second.resolve.kind != ProfileResolveKind::Direct ||
            declaration->second.resolve.addend != 0) {
            return {false, "StaticFindObject requires direct entry evidence"};
        }
        const auto pattern = abc::mem::Pattern::Parse(declaration->second.pattern);
        if (pattern.Size() == 0 || !Contains(*module, symbol->address, pattern.Size())) {
            return {false, "StaticFindObject entry evidence is outside the module"};
        }
        std::vector<std::uint8_t> bytes(pattern.Size());
        if (!memory.Read(symbol->address, bytes.data(), bytes.size()) ||
            pattern.FindAll(bytes, 1).empty()) {
            return {false, "StaticFindObject entry differs from the Profile"};
        }
    }
    const auto call = wrapper->address + static_cast<std::uintptr_t>(call_offset->second);
    std::array<std::uint8_t, 5> bytes{};
    if (!memory.Read(call, bytes.data(), bytes.size()) || bytes[0] != 0xE8U) {
        return {false, "StaticFindObject implementation call is not E8"};
    }
    std::int32_t displacement{};
    std::memcpy(&displacement, bytes.data() + 1, sizeof(displacement));
    const auto target = static_cast<std::intptr_t>(call + bytes.size()) + displacement;
    if (target <= 0 || static_cast<std::uintptr_t>(target) != implementation->address) {
        return {false, "StaticFindObject implementation target differs from the Profile"};
    }
    return {true, {}};
}

}  // namespace

void RegisterUeObjectLookupValidator(
    FeatureLayoutValidatorRegistry& validators, const UeEnginePolicy& policy,
    const UeGenerationTraits& traits) {
    validators.Register(
        std::string(traits.static_find_object_validator),
        policy.object_lookup ? policy.object_lookup : FeatureLayoutValidatorRegistry::Validator{
            [traits](const BuildProfile& profile, std::string_view feature,
                     const ProfileResolutionSnapshot& snapshot, const SymbolMemory& memory) {
                return ValidateStaticFindObjectAbi(profile, feature, snapshot, memory, traits);
            }});
}

UeObjectLookup CreateUeObjectLookup(
    const BuildProfile& profile,
    const ProfileResolutionSnapshot& resolution,
    const SymbolMemory& memory, const UeEnginePolicy& policy,
    const UeGenerationTraits& traits) {
    const FeatureLayoutValidatorRegistry::Validator default_validator =
        [traits](const BuildProfile& p, std::string_view f,
                 const ProfileResolutionSnapshot& s, const SymbolMemory& m) {
            return ValidateStaticFindObjectAbi(p, f, s, m, traits);
        };
    const auto& validate = policy.object_lookup ? policy.object_lookup : default_validator;
    if (!validate(
            profile, traits.object_find_feature, resolution, memory).valid) {
        return {};
    }
    const auto* const symbol = resolution.FindSymbol(traits.static_find_object_symbol);
    if (symbol == nullptr || !symbol->Available()) return {};

    using StaticFindObjectFn = void*(__fastcall*)(void*, void*, const wchar_t*, bool);
    const auto find_object = reinterpret_cast<StaticFindObjectFn>(symbol->address);
    return [find_object](const wchar_t* const full_path) -> std::uintptr_t {
        if (full_path == nullptr) return 0;
        return reinterpret_cast<std::uintptr_t>(
            find_object(nullptr, nullptr, full_path, false));
    };
}

}  // namespace ue
ABC_NAMESPACE_END
