#pragma once
#include <abc/ue/reflection_query.hpp>
#include <abc/ue5/symbol_resolver.hpp>
#include <abc/ue5/engine_policy.hpp>

ABC_NAMESPACE_BEGIN
namespace ue5 {
using Ue5ReflectionQueryContext = ue::UeReflectionQueryContext;
using Ue5ReflectionQueryOptions = ue::UeReflectionQueryOptions;

[[nodiscard]] inline std::string ExecuteUe5ReflectionQuery(
    const Ue5ReflectionQueryContext& context, std::string_view request) noexcept {
    Ue5ReflectionQueryContext bound = context;
    bound.traits = &ue::kUe5Traits;
    return ue::ExecuteUeReflectionQuery(bound, request);
}
}  // namespace ue5
ABC_NAMESPACE_END
