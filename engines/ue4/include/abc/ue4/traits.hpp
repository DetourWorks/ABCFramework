#pragma once
#include <abc/ue/traits.hpp>

ABC_NAMESPACE_BEGIN
namespace ue4 {
using ue::UeGeneration;
using ue::UeGenerationTraits;
using ue::UeVectorPrecision;
inline constexpr const UeGenerationTraits& kTraits = ue::kUe4Traits;
}  // namespace ue4
ABC_NAMESPACE_END
