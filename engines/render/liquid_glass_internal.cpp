#include <abc/render_glass_internal.hpp>

#include <algorithm>
#include <cmath>

// Bytecode compiled from the common material shaders by fxc at build time. Both hosts draw
// with it: D3D12 accepts the same shader model 5.0 bytecode D3D11 does.
#include "abc/shaders/kGlassBlurPs.h"
#include "abc/shaders/kGlassDownsamplePs.h"
#include "abc/shaders/kGlassFullScreenVs.h"
#include "abc/shaders/kGlassSurfacePs.h"
#include "abc/shaders/kGlassSurfaceVs.h"

ABC_NAMESPACE_BEGIN
namespace glass::detail {
namespace {
RendererCallbacks g_callbacks{};
bool g_palette_tint{true};
}
RendererCallbacks RendererBackendCallbacks() noexcept { return g_callbacks; }
bool RendererPaletteTint() noexcept { return g_palette_tint; }
void ResetRendererBackend() noexcept { g_callbacks = {}; }
void SetRendererPaletteTint(bool enabled) noexcept { g_palette_tint = enabled; }
void InstallRendererBackend(RendererCallbacks callbacks, bool palette_tint) noexcept {
    g_callbacks = callbacks;
    g_palette_tint = palette_tint;
}


constinit const std::span<const BYTE> full_screen_vs{kGlassFullScreenVs};
constinit const std::span<const BYTE> surface_vs{kGlassSurfaceVs};
constinit const std::span<const BYTE> downsample_ps{kGlassDownsamplePs};
constinit const std::span<const BYTE> blur_ps{kGlassBlurPs};
constinit const std::span<const BYTE> surface_ps{kGlassSurfacePs};

namespace {

// Project the destination's pixel edges into the source texture. Keep the viewport and
// UVs at their original sizes, including for odd dimensions. Only the scissor changes.
RECT PixelBounds(const ImRect& area, const Extent from, const Extent to,
    const float border_x = 0.0f, const float border_y = 0.0f) noexcept {
    if (area.Min.x >= area.Max.x || area.Min.y >= area.Max.y) return {};
    const float sx = static_cast<float>(to.width) / static_cast<float>(from.width);
    const float sy = static_cast<float>(to.height) / static_cast<float>(from.height);
    const auto pixel = [](const float value, const UINT limit) {
        return static_cast<LONG>(std::clamp(value, 0.0f, static_cast<float>(limit)));
    };
    return {pixel(std::floor(area.Min.x * sx - border_x), to.width),
        pixel(std::floor(area.Min.y * sy - border_y), to.height),
        pixel(std::ceil(area.Max.x * sx + border_x), to.width),
        pixel(std::ceil(area.Max.y * sy + border_y), to.height)};
}

}  // namespace

CapturePlan PlanCapture(const Command& command, const Extent full, const Extent half,
    const Extent quarter) noexcept {
    CapturePlan plan;
    const Extent sizes[LevelCount]{full, half, half, quarter, quarter};
    plan.count = command.blur ? (command.deep ? std::size(kBlurPasses) : 8) : 0;
    // A sharp capture needs only its own source rectangle. For a full-screen
    // blur all intermediate levels already cover their complete targets.
    if (command.bounded_copy && !command.blur) {
        plan.copy = PixelBounds(command.sampled_region, full, full);
        return plan;
    }
    if (command.bounded_copy && command.light_blur_only) plan.count = 3;
    const auto& blur = command.blurred_region;
    if (!command.bounded_copy || (blur.Min.x <= 0 && blur.Min.y <= 0 &&
        blur.Max.x >= full.width && blur.Max.y >= full.height)) {
        plan.copy = {0, 0, static_cast<LONG>(full.width), static_cast<LONG>(full.height)};
        for (std::size_t i = 0; i < plan.count; ++i) {
            const Extent target = sizes[kBlurPasses[i].target];
            plan.passes[i] = {0, 0, static_cast<LONG>(target.width), static_cast<LONG>(target.height)};
        }
        return plan;
    }
    RECT needed[LevelCount]{};
    needed[Sharp] = PixelBounds(command.sampled_region, full, full);
    // The surface shader samples each level with a bilinear sampler.
    needed[Half] = PixelBounds(blur, full, half, 1, 1);
    if (!command.light_blur_only) needed[Quarter] = PixelBounds(blur, full, quarter, 1, 1);
    for (std::size_t i = plan.count; i-- > 0;) {
        const BlurPass& pass = kBlurPasses[i];
        const RECT region = needed[pass.target];
        plan.passes[i] = region;
        needed[pass.target] = {}; // An earlier write to this ping-pong level has different readers.
        if (!HasPixels(region)) continue;
        // ps_down samples +/-1 texel on both axes. ps_blur's outermost sample is
        // 3.23077 * spread on one axis. Include the footprint of linear filtering.
        constexpr float outer_tap = 3.231f;
        const float x = pass.spread ? outer_tap * pass.spread * pass.dx : 1.0f;
        const float y = pass.spread ? outer_tap * pass.spread * pass.dy : 1.0f;
        const RECT reads = PixelBounds(ImRect(static_cast<float>(region.left), static_cast<float>(region.top),
            static_cast<float>(region.right), static_cast<float>(region.bottom)),
            sizes[pass.target], sizes[pass.source], x + 1.0f, y + 1.0f);
        UnionRect(&needed[pass.source], &needed[pass.source], &reads);
    }
    plan.copy = needed[Sharp];
    return plan;
}

bool DrawCallbackScope::Prepare(ImDrawData& data, bool replay) noexcept {
    const auto backend = RendererBackendCallbacks();
    try {
        for (ImDrawList* list : data.CmdLists) {
            for (ImDrawCmd& command : list->CmdBuffer) {
                const auto fn = command.UserCallback;
                if (!fn || fn == ImDrawCallback_ResetRenderState) continue;
                if (fn == backend.capture || fn == backend.surface) {
                    has_materials_ = true;
                    continue;
                }
                entries_.push_back({&command, fn, command.UserCallbackData});
            }
        }
    } catch (...) {
        return false;
    }
    // Install only after the vector has stopped growing. Each callback
    // receives the original command, including its original data pointer.
    for (auto& entry : entries_) {
        // An automatic replay can outlive the submitting extension and its
        // per-frame data. Only built-in material commands have frame ownership.
        if (replay) {
            entry.command->UserCallback = ImDrawCallback_ResetRenderState;
            entry.command->UserCallbackData = nullptr;
            continue;
        }
        entry.command->UserCallbackData = &entry;
        entry.command->UserCallback = [](const ImDrawList* list, const ImDrawCmd* command) noexcept {
            const auto& original = *static_cast<const Entry*>(command->UserCallbackData);
            original.Restore();
            try {
                original.callback(list, command);
            } catch (...) {
                // Let the backend process reset commands and finish this frame.
            }
        };
    }
    return true;
}

DrawCallbackScope::~DrawCallbackScope() {
    // The backend can return early, or skip a clipped command.
    for (const auto& entry : entries_) entry.Restore();
}

} // namespace glass::detail
ABC_NAMESPACE_END
