#pragma once
#include <abc/render/dx12/renderer.hpp>
ABC_NAMESPACE_BEGIN
namespace render::dx12 {
using Dx12RendererOptions = RendererOptions;
[[nodiscard]] std::shared_ptr<IEmbeddedRenderer> CreateDx12EmbeddedRenderer(RendererOptions options = {});
[[nodiscard]] HookTargets DiscoverHookTargets(const RenderIdentity&);
[[nodiscard]] std::shared_ptr<UiResourceRenderBackend> CreateEmbeddedUiResourceRenderBackend(EmbeddedState&) noexcept;
}
ABC_NAMESPACE_END
