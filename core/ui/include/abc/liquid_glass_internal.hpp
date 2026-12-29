#pragma once

#include <abc/liquid_glass.hpp>



ABC_NAMESPACE_BEGIN
namespace glass::detail {

// Installed once when a renderer is created. ImGui records the backend's own
// callbacks, so each command has the same identity for planning and execution.
struct RendererCallbacks {
    ImDrawCallback capture{};
    ImDrawCallback surface{};
    void (*shutdown)() noexcept{};
};

// The selected renderer installs its callbacks; recorded commands stay GPU-neutral.
RendererCallbacks RendererBackendCallbacks() noexcept;
bool RendererPaletteTint() noexcept;
void ResetRendererBackend() noexcept;
void SetRendererPaletteTint(bool enabled) noexcept;
void InstallRendererBackend(RendererCallbacks callbacks, bool palette_tint) noexcept;

struct alignas(16) GlassConstants final {
    float screen[4]{};
    float rect[4]{};
    float shape[4]{};
    float tint[4]{};
    float optics[4]{};
    float light[4]{};
    float shadow[4]{};
    float extra[4]{};
    float edge[4]{};
    float sector[4]{};  // ring center, mid angle, half aperture; zero aperture = box
    float ring[4]{};    // inner radius, outer radius
};

enum class CommandKind : std::uint8_t { Capture, Surface };

// The trailing alignment is part of the GPU command ABI.
#if defined(_MSC_VER)
#pragma warning(push)
#pragma warning(disable: 4324)
#endif
struct Command final {
    CommandKind kind{CommandKind::Surface};
    int frame{};
    bool clip{true};
    bool blur{true};
    bool deep{false};
    GlassConstants constants;
    ImRect sampled_region;
    ImRect blurred_region;
    bool bounded_copy{};
    bool can_reuse_surface_state{};
    bool followed_by_surface{};
    bool light_blur_only{};
};
#if defined(_MSC_VER)
#pragma warning(pop)
#endif

} // namespace glass::detail
ABC_NAMESPACE_END
