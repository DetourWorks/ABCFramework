#pragma once
#include <abc/brand_config.hpp>

#include <abc/ue/symbol_resolver.hpp>
#include <abc/ue/engine_policy.hpp>
#include <abc/ue/traits.hpp>

#include <cstddef>
#include <cstdint>
#include <string>
#include <string_view>

ABC_NAMESPACE_BEGIN
namespace ue {

// Bounds a diagnostic reflection request so a pipe client cannot turn object
// discovery into an unbounded game-thread or worker-thread operation.
struct UeReflectionQueryOptions final {
    std::size_t maximum_results{256};
    std::size_t maximum_objects_per_request{262144};
    UeFTextReadPolicy ftext_read_policy{UeFTextReadPolicy::ProfileDefined};
    bool reject_zero_name{};
    bool include_function_subclasses{true};
};

// Reflection queries are deliberately read-only and operate only on a
// Runtime-selected profile whose current symbols and feature
// validators have passed. They enumerate metadata; they never invoke
// ProcessEvent or expose a mutable UObject handle.
struct UeReflectionQueryContext final {
    const BuildProfile& profile;
    const ProfileResolutionSnapshot& resolution;
    const SymbolMemory& memory;
    UeReflectionQueryOptions options{};
    const UeGenerationTraits* traits{&kUe5Traits};
};

// Supported requests:
//   actors <filter|*> [limit] [cursor]
//   functions <filter|*> [limit] [cursor]
// Filters are ASCII case-insensitive substrings. A cursor is the next actor
// or GObjects slot to inspect and makes large catalogs resumable.
[[nodiscard]] std::string ExecuteUeReflectionQuery(
    const UeReflectionQueryContext& context,
    std::string_view request) noexcept;

}  // namespace ue
ABC_NAMESPACE_END
