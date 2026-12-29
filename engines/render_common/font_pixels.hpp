#pragma once

#include <abc/brand_config.hpp>
#include <imgui.h>
#include <cstddef>

ABC_NAMESPACE_BEGIN
namespace render::detail {

inline void ExpandFontPixels(unsigned int* pixels, const unsigned char* alpha, std::size_t count) noexcept {
    for (std::size_t i = 0; i < count; ++i)
        pixels[i] = IM_COL32(255, 255, 255, static_cast<unsigned int>(alpha[i]));
}

// Both backends upload RGBA. Drop the alpha bitmap before allocating the
// device texture, particularly when rebuilding a large atlas after a reset.
inline bool PrepareFontPixels(ImFontAtlas& atlas) {
    if (atlas.TexPixelsRGBA32) return true;
    const auto* alpha = atlas.TexPixelsAlpha8;
    if (!alpha) return false;
    const auto count = static_cast<std::size_t>(atlas.TexWidth) * atlas.TexHeight;
    auto* pixels = static_cast<unsigned int*>(ImGui::MemAlloc(count * sizeof(unsigned int)));
    if (!pixels) return false;
    ExpandFontPixels(pixels, alpha, count);
    atlas.ClearTexData();
    atlas.TexPixelsRGBA32 = pixels;
    return true;
}

}  // namespace render::detail
ABC_NAMESPACE_END
