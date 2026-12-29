#pragma once

#include <abc/brand_config.hpp>
#include <imgui.h>
#include <cstdint>
#include <memory>
#include <vector>

ABC_NAMESPACE_BEGIN
namespace render::detail {

// The backend owns the host texture. A combined atlas is uploaded separately
// and remains usable when ImGui invalidates its own device objects.
struct PluginFontAtlas final : ImFontAtlas {
    inline static char tag{};
    std::shared_ptr<ImFontAtlas> host;
    std::vector<std::shared_ptr<const std::vector<std::uint8_t>>> inputs;
    ImTextureID texture{};

    PluginFontAtlas() { UserData = &tag; }
    static PluginFontAtlas* From(ImFontAtlas* atlas) noexcept {
        return atlas->UserData == &tag ? static_cast<PluginFontAtlas*>(atlas) : nullptr;
    }
};

}  // namespace render::detail
ABC_NAMESPACE_END
