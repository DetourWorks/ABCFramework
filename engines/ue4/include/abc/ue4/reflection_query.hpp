#pragma once
#include <abc/ue/reflection_query.hpp>
#include <abc/ue4/symbol_resolver.hpp>
#include <abc/ue4/engine_policy.hpp>

ABC_NAMESPACE_BEGIN
namespace ue4 {
using Ue4ReflectionQueryContext = ue::UeReflectionQueryContext;
using Ue4ReflectionQueryOptions = ue::UeReflectionQueryOptions;

[[nodiscard]] inline std::string ExecuteUe4ReflectionQuery(
    const Ue4ReflectionQueryContext& context, std::string_view request) noexcept {
    Ue4ReflectionQueryContext bound = context;
    bound.traits = &ue::kUe4Traits;
    return ue::ExecuteUeReflectionQuery(bound, request);
}
}  // namespace ue4
ABC_NAMESPACE_END
