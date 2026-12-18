#pragma once

#include <abc/render/embedded_host.hpp>
#include <string>

ABC_NAMESPACE_BEGIN
namespace render::dx11 {

[[nodiscard]] HookTargets DiscoverD3D11HookTargets(const std::wstring& probe_class_name);

} // namespace render::dx11
ABC_NAMESPACE_END
