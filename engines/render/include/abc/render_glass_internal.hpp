#pragma once
#include <abc/liquid_glass_internal.hpp>
#include <Windows.h>
#include <array>
#include <iterator>
#include <span>
#include <vector>
ABC_NAMESPACE_BEGIN
namespace glass::detail {
extern const std::span<const BYTE> full_screen_vs;
extern const std::span<const BYTE> surface_vs;
extern const std::span<const BYTE> downsample_ps;
extern const std::span<const BYTE> blur_ps;
extern const std::span<const BYTE> surface_ps;

// Keep exceptions from third-party draw callbacks inside the backend's
// submission loop so ImGui still restores the device and its render state.
class DrawCallbackScope final {
public:
    DrawCallbackScope() = default;
    DrawCallbackScope(const DrawCallbackScope&) = delete;
    DrawCallbackScope& operator=(const DrawCallbackScope&) = delete;
    ~DrawCallbackScope();
    [[nodiscard]] bool Prepare(ImDrawData& data, bool replay) noexcept;
    [[nodiscard]] bool HasExternal() const noexcept { return !entries_.empty(); }
    [[nodiscard]] bool HasMaterials() const noexcept { return has_materials_; }

private:
    struct Entry {
        ImDrawCmd* command;
        ImDrawCallback callback;
        void* user;

        void Restore() const noexcept {
            command->UserCallback = callback;
            command->UserCallbackData = user;
        }
    };
    std::vector<Entry> entries_;
    bool has_materials_{};
};

struct alignas(16) PassConstants final {
    float texel[4]{};
    float pass[4]{};
};

// The same schedule drives both backends and the calculation of each filter's input pixels.
enum BackdropLevel : std::size_t { Sharp, Half, HalfScratch, Quarter, QuarterScratch, LevelCount };
struct BlurPass final {
    BackdropLevel source;
    BackdropLevel target;
    float dx, dy, spread;  // zero spread selects the 2x2 downsample
};
inline constexpr BlurPass kBlurPasses[]{
    {Sharp, Half, 0, 0, 0}, {Half, HalfScratch, 1, 0, 1}, {HalfScratch, Half, 0, 1, 1},
    {Half, Quarter, 0, 0, 0},
    {Quarter, QuarterScratch, 1, 0, 1.2f}, {QuarterScratch, Quarter, 0, 1, 1.2f},
    {Quarter, QuarterScratch, 1, 0, 1.8f}, {QuarterScratch, Quarter, 0, 1, 1.8f},
    {Quarter, QuarterScratch, 1, 0, 2.6f}, {QuarterScratch, Quarter, 0, 1, 2.6f},
    {Quarter, QuarterScratch, 1, 0, 3.8f}, {QuarterScratch, Quarter, 0, 1, 3.8f},
};
struct Extent final { UINT width, height; };
struct CapturePlan final {
    RECT copy{};
    std::array<RECT, std::size(kBlurPasses)> passes{};
    std::size_t count{};
};

inline bool HasPixels(const RECT& r) noexcept { return r.left < r.right && r.top < r.bottom; }



CapturePlan PlanCapture(const Command& command, Extent full, Extent half, Extent quarter) noexcept;
} // namespace glass::detail
ABC_NAMESPACE_END
