#pragma once

#include <abc/ue/profile_runtime.hpp>
#include <abc/ue5/traits.hpp>

ABC_NAMESPACE_BEGIN
namespace ue5 {

using ue::UeProfileRuntime;
using ue::UeProfileRuntimeOptions;
using ue::UeProfileRuntimeSnapshot;

[[nodiscard]] inline UeProfileRuntimeOptions DefaultUe5ProfileRuntimeOptions() {
    UeProfileRuntimeOptions options;
    options.traits = ue::kUe5Traits;
    return options;
}

}  // namespace ue5
ABC_NAMESPACE_END
