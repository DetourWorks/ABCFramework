#pragma once

#include <abc/ue/profile_runtime.hpp>
#include <abc/ue4/traits.hpp>

ABC_NAMESPACE_BEGIN
namespace ue4 {

using ue::UeProfileRuntime;
using ue::UeProfileRuntimeOptions;
using ue::UeProfileRuntimeSnapshot;

[[nodiscard]] inline UeProfileRuntimeOptions DefaultUe4ProfileRuntimeOptions() {
    UeProfileRuntimeOptions options;
    options.traits = ue::kUe4Traits;
    return options;
}

}  // namespace ue4
ABC_NAMESPACE_END
