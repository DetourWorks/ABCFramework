#pragma once

#include <abc/brand_abi_aliases.hpp>
#include <cstddef>

ABC_NAMESPACE_BEGIN

// The original v1 prefix remains valid when optional controls are appended.
[[nodiscard]] inline bool HasUiServiceV1Prefix(const abi::UiServiceV1* service) noexcept {
#if ABC_SDK_UI_HAS_COMBO
    // The pre-combo SDK ends at button_selected. The proxy checks each
    // later field against the actual size before advertising it to plugins.
    constexpr auto minimum_size = offsetof(abi::UiServiceV1, combo);
#else
    constexpr auto minimum_size = offsetof(abi::UiServiceV1, checkbox_square);
#endif
    return service && service->struct_size >= minimum_size &&
        service->service_version == abi::kUI_SERVICE_V1_VERSION;
}

ABC_NAMESPACE_END
