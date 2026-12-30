#pragma once
#include <abc/ue/profile_validation.hpp>
#include <abc/ue5/symbol_resolver.hpp>

ABC_NAMESPACE_BEGIN
namespace ue5::validation_detail {
using ue::validation_detail::AddAddress;
using ue::validation_detail::Contains;
using ue::validation_detail::FeatureFailure;
using ue::validation_detail::FiniteVector;
using ue::validation_detail::IsExecutableProtection;
using ue::validation_detail::IsReadableProtection;
using ue::validation_detail::kMaximumSemanticActorProbe;
using ue::validation_detail::kMaximumSemanticActors;
using ue::validation_detail::kMaximumSemanticLayoutOffset;
using ue::validation_detail::kMaximumSemanticLocalPlayers;
using ue::validation_detail::kMaximumUFunctionHeaderOffset;
using ue::validation_detail::LayoutValue;
using ue::validation_detail::PointerShape;
using ue::validation_detail::ReadAt;
using ue::validation_detail::ReadableAddress;
using ue::validation_detail::ReadPointerAt;
using ue::validation_detail::RuntimeObjectInitializationPending;
using ue::validation_detail::SemanticLayoutValue;
using ue::validation_detail::ValidatePointer;
using Ue5LocalPlayerChain = ue::validation_detail::UeLocalPlayerChain;
using Ue5LocalPlayerLayout = ue::validation_detail::UeLocalPlayerLayout;

inline bool ReadUe5LocalPlayerLayout(const BuildProfile& profile, Ue5LocalPlayerLayout& layout, std::string& error) {
    return ue::validation_detail::ReadUeLocalPlayerLayout(profile, layout, error);
}

inline bool ReadUe5World(const ProfileResolutionSnapshot& snapshot, const SymbolMemory& memory,
                         std::uintptr_t& world, std::string& error) {
    return ue::validation_detail::ReadUeWorld(snapshot, memory, world, error, ue::kUe5Traits);
}

inline bool ReadUe5LocalPlayerChain(const BuildProfile& profile, const ProfileResolutionSnapshot& snapshot,
                                    const SymbolMemory& memory, Ue5LocalPlayerChain& chain,
                                    bool& complete, std::string& error) {
    return ue::validation_detail::ReadUeLocalPlayerChain(profile, snapshot, memory, chain, complete, error, ue::kUe5Traits);
}
}  // namespace ue5::validation_detail
ABC_NAMESPACE_END
