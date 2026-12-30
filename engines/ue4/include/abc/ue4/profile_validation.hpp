#pragma once
#include <abc/ue/profile_validation.hpp>
#include <abc/ue4/symbol_resolver.hpp>

ABC_NAMESPACE_BEGIN
namespace ue4::validation_detail {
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
using Ue4LocalPlayerChain = ue::validation_detail::UeLocalPlayerChain;
using Ue4LocalPlayerLayout = ue::validation_detail::UeLocalPlayerLayout;

inline bool ReadUe4LocalPlayerLayout(const BuildProfile& profile, Ue4LocalPlayerLayout& layout, std::string& error) {
    return ue::validation_detail::ReadUeLocalPlayerLayout(profile, layout, error);
}

inline bool ReadUe4World(const ProfileResolutionSnapshot& snapshot, const SymbolMemory& memory,
                         std::uintptr_t& world, std::string& error) {
    return ue::validation_detail::ReadUeWorld(snapshot, memory, world, error, ue::kUe4Traits);
}

inline bool ReadUe4LocalPlayerChain(const BuildProfile& profile, const ProfileResolutionSnapshot& snapshot,
                                    const SymbolMemory& memory, Ue4LocalPlayerChain& chain,
                                    bool& complete, std::string& error) {
    return ue::validation_detail::ReadUeLocalPlayerChain(profile, snapshot, memory, chain, complete, error, ue::kUe4Traits);
}
}  // namespace ue4::validation_detail
ABC_NAMESPACE_END
