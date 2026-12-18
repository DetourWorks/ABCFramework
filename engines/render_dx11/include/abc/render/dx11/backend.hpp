#pragma once

#include <abc/render/embedded_host.hpp>
#include <memory>

ABC_NAMESPACE_BEGIN
namespace render::dx11 {

struct Dx11RendererOptions final {
    bool proxy_swap_chain_support{};
};

[[nodiscard]] std::shared_ptr<IEmbeddedRenderer>
CreateDx11EmbeddedRenderer(Dx11RendererOptions options = {});

} // namespace render::dx11
ABC_NAMESPACE_END
