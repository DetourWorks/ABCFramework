#pragma once
#include <abc/ue/traits.hpp>

ABC_NAMESPACE_BEGIN
namespace ue5 {
using ue::UeGeneration;
using ue::UeGenerationTraits;
using ue::UeVectorPrecision;
inline constexpr const UeGenerationTraits& kTraits = ue::kUe5Traits;
}  // namespace ue5
ABC_NAMESPACE_END
