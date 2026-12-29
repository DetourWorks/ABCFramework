#pragma once

#include <abc/render/dx12/render_state.hpp>

ABC_NAMESPACE_BEGIN
namespace render {
struct EmbeddedState;
class PerformanceTimer;

namespace dx12 {

inline RenderState& GetState(EmbeddedState& owner) noexcept {
    return *static_cast<RenderState*>(owner.backend->Data(EmbeddedRenderApi::D3D12));
}
inline const RenderState& GetState(const EmbeddedState& owner) noexcept {
    return *static_cast<const RenderState*>(owner.backend->Data(EmbeddedRenderApi::D3D12));
}
struct RendererOptions {
    std::shared_ptr<frame_aux::IChannel> auxiliary;
    std::function<std::optional<std::string>()> auxiliary_key;
    bool render_on_submission{};
    bool preserve_queue_on_plain_resize{true};
};
[[nodiscard]] std::shared_ptr<IEmbeddedRenderer> CreateRenderer(RendererOptions options = {});
bool ReleaseGraphics(EmbeddedState&, RendererLifecycle, bool force = false);
std::string DescribeEmbeddedSubmissionTarget();

struct Frame {
    Microsoft::WRL::ComPtr<ID3D12Resource> back_buffer;
    FrameContext* context{};
    D3D12_CPU_DESCRIPTOR_HANDLE render_target{};
    std::uint64_t capture_generation{};
    bool probing{};
};

bool Initialize(EmbeddedState& state, IDXGISwapChain* swap_chain);
bool BeginFrame(EmbeddedState& state, IDXGISwapChain* swap_chain, ID3D12CommandQueue* submission,
    std::uintptr_t presented_buffer, Frame& frame, PerformanceTimer& setup_timer, bool sampled);
std::optional<UINT> TryLockSubmission(EmbeddedState& state, std::unique_lock<std::mutex>& render_lock,
    std::uintptr_t presented_buffer);
bool Submit(EmbeddedState& state, const Frame& frame,
    std::optional<UINT> submission_present, bool sampled, bool replay = false);
void CancelFrame(EmbeddedState& state, const Frame& frame) noexcept;
bool ResolvePendingSubmission(EmbeddedState& state);
bool DrainForShutdown(EmbeddedState& state);
void ReleaseDevice(RenderState& device);
void ReleaseSwapChain(EmbeddedState& state);

bool DrainFramesForResize(EmbeddedState& state);
void ClearPendingResizeQueue(EmbeddedState& state) noexcept;
void SelectPendingResizeQueue(EmbeddedState& state, UINT present_queue_count,
    IUnknown* const* present_queues, bool validate_present_queues) noexcept;
void CompleteResize(EmbeddedState& state, HRESULT result);

void CaptureCommandQueue(EmbeddedState&, ID3D12CommandQueue*);

}  // namespace dx12
}  // namespace render
ABC_NAMESPACE_END
