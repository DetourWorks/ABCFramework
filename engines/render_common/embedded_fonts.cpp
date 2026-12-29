#include <abc/render/embedded_fonts.hpp>
#include "font_recovery.hpp"
#include <abc/render/embedded_host.hpp>
#include <abc/platform_ui_theme.hpp>

#include <imgui.h>
#include <imgui_internal.h>

#include <algorithm>
#include <atomic>
#include <chrono>
#include <cmath>
#include <cstring>
#include <utility>

ABC_NAMESPACE_BEGIN
namespace render {
namespace {

// Large mixed CJK atlases can jump from 8192 to 16384 rows for just a few
// extra glyphs. Keep the same packed pixels and one border row, and remap
// only the vertical UVs. Do this before any draw list can observe the atlas.
void TrimAtlasPadding(ImFontAtlas& atlas) noexcept {
    constexpr std::uint64_t kMaxPaddedBytes = 128ull * 1024 * 1024;
    if (static_cast<std::uint64_t>(atlas.TexWidth) * atlas.TexHeight * 4 <= kMaxPaddedBytes ||
        (atlas.Flags & ImFontAtlasFlags_NoPowerOfTwoHeight)) return;
    int bottom = 0;
    for (const auto& rect : atlas.CustomRects)
        if (rect.IsPacked()) bottom = (std::max)(bottom, rect.Y + rect.Height);
    for (const auto* font : atlas.Fonts)
        for (const auto& glyph : font->Glyphs)
            bottom = (std::max)(bottom, static_cast<int>(std::ceil(glyph.V1 * atlas.TexHeight)));
    if (bottom + 1 >= atlas.TexHeight) return;
    const auto size = static_cast<std::size_t>(atlas.TexWidth) * (bottom + 1);
    auto* alpha = static_cast<unsigned char*>(ImGui::MemAlloc(size));
    if (!alpha) return;
    std::memcpy(alpha, atlas.TexPixelsAlpha8, size);
    atlas.ClearTexData();
    atlas.TexPixelsAlpha8 = alpha;
    const float scale = static_cast<float>(atlas.TexHeight) / (bottom + 1);
    atlas.TexHeight = bottom + 1;
    atlas.TexUvScale.y *= scale;
    atlas.TexUvWhitePixel.y *= scale;
    for (auto& line : atlas.TexUvLines) {
        line.y *= scale;
        line.w *= scale;
    }
    for (auto* font : atlas.Fonts) {
        for (auto& glyph : font->Glyphs) {
            glyph.V0 *= scale;
            glyph.V1 *= scale;
        }
    }
}

const ImWchar* GlyphRangeFor(ImFontAtlas& atlas, const UiGlyphRange range) noexcept {
    switch (range) {
    case UiGlyphRange::Cyrillic:
        return atlas.GetGlyphRangesCyrillic();
    case UiGlyphRange::Japanese:
        return atlas.GetGlyphRangesJapanese();
    case UiGlyphRange::ChineseFull:
        return atlas.GetGlyphRangesChineseFull();
    case UiGlyphRange::PrivateUse: {
        static constexpr ImWchar kPrivateUse[]{0xE000, 0xF8FF, 0};
        return kPrivateUse;
    }
    default:
        return atlas.GetGlyphRangesDefault();
    }
}

}  // namespace

struct FontRaster {
    struct Source {
        std::uint64_t id{};
        std::shared_ptr<const std::vector<std::uint8_t>> bytes;
        float pixels{};
        const ImWchar* ranges{};
        ImFont* font{};
    };
    std::atomic_bool cancelled{};
    std::vector<Source> sources;
    std::shared_ptr<detail::PluginFontAtlas> atlas;
    std::unique_ptr<EmbeddedFontTexture> texture;

    void Build(std::shared_ptr<ImFontAtlas> owner, std::vector<ImFontConfig> host,
        ImFontAtlasFlags flags, ImFontBuilderIO builder) {
        auto result = std::make_shared<detail::PluginFontAtlas>();
        result->host = std::move(owner);
        result->Flags = flags;
        for (auto& source : host) {
            // ImGui 1.91 copies a non-owned input in AddFont. Register the
            // existing pointer first, then mark the new source as borrowed.
            source.FontDataOwnedByAtlas = true;
            source.DstFont = nullptr;
            if (!result->AddFont(&source)) return;
            result->Sources.back().FontDataOwnedByAtlas = false;
        }
        result->inputs.reserve(sources.size());
        for (auto& source : sources) {
            // The registry may replace or revoke this input during a scale change.
            // Pin the exact bytes for this generation and borrow them as above.
            result->inputs.push_back(source.bytes);
            ImFontConfig config;
            config.FontDataOwnedByAtlas = true;
            source.font = result->AddFontFromMemoryTTF(
                const_cast<std::uint8_t*>(source.bytes->data()),
                static_cast<int>(source.bytes->size()), (std::max)(1.0f, source.pixels),
                &config, source.ranges);
            if (!source.font) return;
            result->Sources.back().FontDataOwnedByAtlas = false;
        }
        result->FontBuilderIO = &builder;
        // The last lease or device can disappear before the worker starts,
        // or during a long CJK bake. Skip uploads of discarded atlases.
        if (cancelled.load(std::memory_order_relaxed) || !result->Build()) return;
        result->FontBuilderIO = nullptr;
        if (cancelled.load(std::memory_order_relaxed)) return;
        if (!result->TexPixelsAlpha8) return;
        TrimAtlasPadding(*result);
        if (!texture->Upload(*result)) return;
        for (auto& source : sources) {
            // ImGui truncates SizePixels. Bake at least one pixel and restore
            // the requested fractional size before the global interface scale.
            source.font->Scale = source.pixels / source.font->FontSize;
        }
        atlas = std::move(result);
    }
};

ImFont* EmbeddedFonts::Find(const std::uint64_t id) const noexcept {
    const auto found = faces_.find(id);
    return found == faces_.end() ? nullptr : found->second.font;
}

void EmbeddedFonts::Prepare(IPluginUiResourceRegistry& registry,
    const std::shared_ptr<PluginScope>& scope, const UiResourceHandle handle,
    const std::uint64_t device_generation) noexcept {
    try {
        const auto resource = registry.ResourceState(scope, handle);
        if (!resource || resource->kind != UiResourceKind::Font || !resource->resource_id ||
            resource->state == UiResourceState::Failed || !resource->font_bytes) return;

        auto& face = faces_[resource->resource_id];
        if (std::none_of(face.leases.begin(), face.leases.end(),
                [handle](const Lease& lease) { return lease.handle == handle; })) {
            face.leases.push_back({scope, handle});
        }
        if (face.bytes == resource->font_bytes &&
            face.pixels == resource->effective_font_size_pixels &&
            face.range == resource->font_glyph_range) {
            // A retry or two scale changes between frames can queue a face
            // already resident in this atlas. No new raster will publish it.
            if (face.font && resource->state == UiResourceState::Queued) {
                static_cast<void>(registry.MarkFontReady(scope, handle, device_generation));
            }
            return;
        }
        face.bytes = resource->font_bytes;
        face.pixels = resource->effective_font_size_pixels;
        face.range = resource->font_glyph_range;
        face.font = nullptr;
        dirty_ = true;
    } catch (...) {
        static_cast<void>(registry.MarkFontFailed(scope, handle));
    }
}

void EmbeddedFonts::Collect(IPluginUiResourceRegistry& registry) {
    for (auto it = faces_.begin(); it != faces_.end();) {
        auto& leases = it->second.leases;
        std::erase_if(leases, [&](const Lease& lease) {
            const auto scope = lease.scope.lock();
            if (!scope) return true;
            const auto state = registry.ResourceState(scope, lease.handle);
            return !state || state->resource_id != it->first ||
                state->state == UiResourceState::Failed;
        });
        if (leases.empty()) {
            it = faces_.erase(it);
            dirty_ = true;
        } else {
            ++it;
        }
    }
}

void EmbeddedFonts::Reclaim(EmbeddedState& state, bool force) noexcept {
    if (!retired_ || (!force && !retired_->CanRelease(state))) return;
#ifdef IMGUI_DISABLE_DEBUG_TOOLS
    const bool busy = state.font_retirement.valid() &&
        state.font_retirement.wait_for(std::chrono::seconds(0)) != std::future_status::ready;
    if (busy && !force) return;
#endif
    // Free the heap slot on Render. The image and CJK glyph storage can
    // take a whole frame to destroy even after the GPU has finished.
    retired_->Release(state);
#ifdef IMGUI_DISABLE_DEBUG_TOOLS
    if (!busy) {
        try {
            state.font_retirement = std::async(std::launch::async,
                [texture = std::move(retired_), atlas = std::move(retired_atlas_)]() mutable {
                    texture.reset();
                    atlas.reset();
                });
            return;
        } catch (...) {
            // The captures release inline if a worker is unavailable.
        }
    }
#endif
    retired_.reset();
    retired_atlas_.reset();
}

void EmbeddedFonts::Select(EmbeddedState& state, std::shared_ptr<ImFontAtlas> atlas,
    std::unique_ptr<EmbeddedFontTexture> texture) noexcept {
    auto& io = ImGui::GetIO();
    io.Fonts = atlas.get();
    io.FontDefault = io.Fonts->Fonts.front();
    static_cast<void>(ApplyPlatformUiFontScale(io.FontGlobalScale));
    ImGui::SetCurrentFont(io.FontDefault);
    auto previous = std::exchange(state.prepared_fonts, std::move(atlas));
    if (active_) {
        retired_atlas_ = std::move(previous);
        retired_ = std::move(active_);
        Reclaim(state, false);
    } else {
        host_ = std::move(previous);
    }
    active_ = std::move(texture);
}

void EmbeddedFonts::Discard(EmbeddedState& state) noexcept {
    auto batch = std::move(raster_);
    if (!batch || !batch->texture) return;
    // If the worker still owns the batch it will release the unpublished
    // result itself. Never touch an upload while it is being prepared.
    if (state.font_raster.valid() &&
        state.font_raster.wait_for(std::chrono::seconds(0)) != std::future_status::ready) {
        batch->cancelled.store(true, std::memory_order_relaxed);
        return;
    }
    batch->texture->FinishUpload(state);
}

void EmbeddedFonts::DeviceLost(EmbeddedState& state) noexcept {
    dirty_ = !faces_.empty();
    Discard(state);
    // The host has drained the device before retiring its descriptor heap.
    Reclaim(state, true);
    if (active_) {
        if (state.imgui_context) {
            // Teardown can run with a different context current. Restore the
            // owning atlas before releasing its replacement's texture.
            auto* previous = ImGui::GetCurrentContext();
            ImGui::SetCurrentContext(state.imgui_context);
            Select(state, std::move(host_), {});
            ImGui::SetCurrentContext(previous);
            Reclaim(state, true);
        } else {
            // The context can be gone while the host retains its CPU atlas
            // for reuse. Detach only our own atlas before its TexID expires.
            auto* atlas = state.prepared_fonts
                ? detail::PluginFontAtlas::From(state.prepared_fonts.get()) : nullptr;
            if (atlas && atlas->host == host_) state.prepared_fonts = std::move(host_);
            else host_.reset();
            active_->Release(state);
            active_.reset();
        }
    }
    for (auto& [id, face] : faces_) face.font = nullptr;
}

void EmbeddedFonts::Publish(IPluginUiResourceRegistry& registry,
    const std::uint64_t generation, const bool success) {
    for (const auto& [id, face] : faces_) {
        for (const auto& lease : face.leases) {
            const auto scope = lease.scope.lock();
            if (!scope) continue;
            const auto state = registry.ResourceState(scope, lease.handle);
            if (!state || state->resource_id != id || state->font_bytes != face.bytes ||
                state->effective_font_size_pixels != face.pixels) continue;
            if (success) {
                static_cast<void>(registry.MarkFontReady(scope, lease.handle, generation));
            } else if (!face.font) {
                static_cast<void>(registry.MarkFontFailed(scope, lease.handle));
            }
        }
    }
}

void EmbeddedFonts::Commit(EmbeddedState& state, IPluginUiResourceRegistry& registry,
    const std::uint64_t device_generation, const TextureFactory& create) noexcept {
    try {
        if (collect_) {
            Collect(registry);
            collect_ = false;
        }
        // Keep at most one previous generation. Its last submission,
        // not the activity of subsequent frames, determines its lifetime.
        Reclaim(state, false);
        if (retired_) return;
        if (dirty_) Discard(state);
        if (dirty_ && faces_.empty()) {
            // The original ImGui texture remains resident. Restore it even
            // if a now-obsolete batch is still being built.
            dirty_ = false;
            if (active_) Select(state, std::move(host_), {});
            return;
        }
        // Only the render thread accesses the future. A superseded batch may
        // finish after an unload, DPI change or device replacement. Never join
        // it from a frame or publish it to the replacement generation.
        if (state.font_raster.valid()) {
            if (state.font_raster.wait_for(std::chrono::seconds(0)) != std::future_status::ready)
                return;
            state.font_raster.get();
        }
        ImGuiIO& io = ImGui::GetIO();
        if (dirty_) {
            if (!io.Fonts->TexID) return;  // Wait for the first backend NewFrame.
            dirty_ = false;
            auto batch = std::make_shared<FontRaster>();
            batch->texture = create();
            for (const auto& [id, face] : faces_) {
                batch->sources.push_back(
                    {id, face.bytes, face.pixels, GlyphRangeFor(*io.Fonts, face.range)});
            }
            // Snapshot only the built-in configs. The task does not read live
            // context state, the resource registry or the platform font cache.
            const auto& base = active_ ? host_ : state.prepared_fonts;
            auto bake = [batch, owner = base,
                            host = std::vector<ImFontConfig>(base->Sources.begin(), base->Sources.end()),
                            flags = base->Flags, builder = *ImFontAtlasGetBuilderForStbTruetype()]() mutable {
                // Drop the job's references here even if the host doesn't
                // poll this future again (the plugin may already be gone).
                auto job = std::move(batch);
                job->Build(std::move(owner), std::move(host), flags, builder);
            };
            raster_ = std::move(batch);
#ifdef IMGUI_DISABLE_DEBUG_TOOLS
            state.font_raster = std::async(std::launch::async, std::move(bake));
            return;
#else
            // ImGui's allocation debugger writes to the current context even
            // for a separate atlas. Debug builds must run this on Render.
            bake();
#endif
        }
        if (!raster_) return;
        using BindResult = EmbeddedFontTexture::BindResult;
        const auto result = raster_->atlas ? raster_->texture->Bind(state, *raster_->atlas)
                                          : BindResult::Failed;
        if (result == BindResult::Pending) return;
        auto batch = std::move(raster_);
        batch->texture->FinishUpload(state);
        if (result == BindResult::Failed) {
            Publish(registry, device_generation, false);
            return;
        }
        batch->atlas->texture = batch->atlas->TexID;
        Select(state, std::move(batch->atlas), std::move(batch->texture));
        for (const auto& source : batch->sources) faces_.at(source.id).font = source.font;
        Publish(registry, device_generation, true);
    } catch (...) {
        Discard(state);
        try {
            Publish(registry, device_generation, false);
        } catch (...) {
        }
    }
}

}  // namespace render
ABC_NAMESPACE_END
