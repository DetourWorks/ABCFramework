#include <abc/render/dx11/ui_resource_backend.hpp>
#include <abc/render/embedded_host.hpp>
#include <abc/platform_ui_theme.hpp>
#include <abc/platform_ui_layout.hpp>

#include <imgui.h>
#include <backends/imgui_impl_dx11.h>

#include <wrl/client.h>

#include <algorithm>
#include <cmath>
#include <cstddef>
#include <cstdint>
#include <cstring>
#include <limits>
#include <memory>
#include <unordered_map>
#include <utility>
#include <vector>

ABC_NAMESPACE_BEGIN
namespace render::dx11 {
namespace {

constexpr std::uint64_t kUiTextureCacheBudgetBytes = 128ULL * 1024ULL * 1024ULL;

[[nodiscard]] bool IsUsableDimension(const float value) noexcept {
    return std::isfinite(value) && value > 0.0F;
}

// Texture cache admission accounts for the logical RGBA texture only.  Direct3D11
// has no staging resource to pad, so there is no second term.

[[nodiscard]] const ImWchar* GlyphRangeFor(
    ImFontAtlas& atlas, const abc::UiGlyphRange range) noexcept {
    switch (range) {
    case abc::UiGlyphRange::Cyrillic:
        return atlas.GetGlyphRangesCyrillic();
    case abc::UiGlyphRange::Japanese:
        return atlas.GetGlyphRangesJapanese();
    case abc::UiGlyphRange::ChineseFull:
        return atlas.GetGlyphRangesChineseFull();
    case abc::UiGlyphRange::PrivateUse: {
        static constexpr ImWchar kPrivateUse[]{0xE000, 0xF8FF, 0};
        return kPrivateUse;
    }
    case abc::UiGlyphRange::Default:
    case abc::UiGlyphRange::Latin:
    default:
        return atlas.GetGlyphRangesDefault();
    }
}

struct LeaseReference final {
    std::weak_ptr<abc::PluginScope> scope;
    abc::UiResourceHandle handle;
};

struct TextureEntry final {
    std::vector<LeaseReference> leases;
    // D3D11 keeps the texture and its view instead; the view pointer is what
    // ImGui draws with, standing in for the D3D12 descriptor below.
    Texture native;

    // Whether this entry already holds something drawable. Which member proves
    // that differs by API, and testing the wrong one silently turns the
    // "already uploaded" check into a miss, re-uploading every single frame.
    [[nodiscard]] bool Resident(const bool immediate) const noexcept {
        // D3D11 only: the shader resource view is what ImGui draws with, so its
        // presence is exactly the residency question.  The `immediate` argument is
        // kept so the call sites stay shaped like the ported source.
        static_cast<void>(immediate);
        return native.view != nullptr;
    }
    std::uint64_t byte_size{};
    std::uint64_t upload_byte_size{};
    std::uint64_t device_generation{};
    std::uint32_t width{};
    std::uint32_t height{};
};

struct FontEntry final {
    std::vector<LeaseReference> leases;
    std::vector<std::uint8_t> bytes;
    float size_pixels{};
    abc::UiGlyphRange glyph_range{abc::UiGlyphRange::Default};
    ImFont* font{};
    bool failed{};
};

class EmbeddedUiResourceRenderBackend final : public abc::UiResourceRenderBackend {
public:
    EmbeddedUiResourceRenderBackend(EmbeddedState& state, RenderState& native) noexcept
        : state_(state), native_(native) {}

    ~EmbeddedUiResourceRenderBackend() override { ReleaseTextures(true); }

    bool PushFont(
        abc::IPluginUiResourceRegistry& registry,
        const std::shared_ptr<abc::PluginScope>& scope,
        const abc::UiResourceHandle handle) noexcept override {
        try {
            if (scope == nullptr || !handle || ImGui::GetCurrentContext() == nullptr) return false;
            const auto resource = registry.ResourceState(scope, handle);
            if (!resource || resource->kind != abc::UiResourceKind::Font ||
                resource->resource_id == 0 || resource->state != abc::UiResourceState::Ready ||
                resource->device_generation != device_generation_) {
                return false;
            }
            const auto found = fonts_.find(resource->resource_id);
            if (found == fonts_.end() || found->second.font == nullptr || found->second.failed) {
                return false;
            }
            TrackLease(found->second.leases, scope, handle);
            ImGui::PushFont(found->second.font);
            ++pushed_fonts_;
            return true;
        } catch (...) {
            return false;
        }
    }

    bool PopFont() noexcept override {
        try {
            if (pushed_fonts_ == 0 || ImGui::GetCurrentContext() == nullptr) return false;
            ImGui::PopFont();
            --pushed_fonts_;
            return true;
        } catch (...) {
            return false;
        }
    }

    bool DrawTexture(
        abc::IPluginUiResourceRegistry& registry,
        const std::shared_ptr<abc::PluginScope>& scope,
        const abc::UiResourceHandle handle,
        const float width,
        const float height,
        const std::uint32_t tint_rgba) noexcept override {
        try {
            if (scope == nullptr || !handle || ImGui::GetCurrentContext() == nullptr) return false;
            const auto resource = registry.ResourceState(scope, handle);
            if (!resource || resource->kind != abc::UiResourceKind::Texture ||
                resource->resource_id == 0 || resource->state != abc::UiResourceState::Ready ||
                resource->device_generation != device_generation_) {
                return false;
            }
            const auto found = textures_.find(resource->resource_id);
            // D3D11 draws with the shader resource view pointer; a missing entry
            // yields a null one, which the emptiness test below rejects.
            const ImTextureID texture_id = reinterpret_cast<ImTextureID>(
                found == textures_.end() ? nullptr : found->second.native.view.Get());
            if (found == textures_.end() || texture_id == ImTextureID{} ||
                found->second.device_generation != device_generation_) {
                return false;
            }
            TrackLease(found->second.leases, scope, handle);
            const float resolved_width = IsUsableDimension(width)
                ? width : static_cast<float>(found->second.width);
            const float resolved_height = IsUsableDimension(height)
                ? height : static_cast<float>(found->second.height);
            if (!IsUsableDimension(resolved_width) || !IsUsableDimension(resolved_height)) return false;
            const ImVec4 tint(
                static_cast<float>(tint_rgba & 0xffU) / 255.0F,
                static_cast<float>((tint_rgba >> 8U) & 0xffU) / 255.0F,
                static_cast<float>((tint_rgba >> 16U) & 0xffU) / 255.0F,
                static_cast<float>((tint_rgba >> 24U) & 0xffU) / 255.0F);
            ImGui::ImageWithBg(
                texture_id,
                ImVec2(resolved_width, resolved_height), ImVec2(0.0F, 0.0F),
                ImVec2(1.0F, 1.0F), ImVec4(0.0F, 0.0F, 0.0F, 0.0F), tint);
            return true;
        } catch (...) {
            return false;
        }
    }

    bool DrawTextureEx(
        abc::IPluginUiResourceRegistry& registry,
        const std::shared_ptr<abc::PluginScope>& scope,
        const abc::UiResourceHandle handle,
        const abc::UiTextureDrawRequest& request) noexcept override {
        try {
            if (scope == nullptr || !handle || ImGui::GetCurrentContext() == nullptr) return false;
            const ImVec2 size(request.width, request.height);
            if (!IsUsableDimension(size.x) || !IsUsableDimension(size.y)) return false;
            const auto resource = registry.ResourceState(scope, handle);
            if (!resource || resource->kind != abc::UiResourceKind::Texture ||
                resource->resource_id == 0 || resource->state != abc::UiResourceState::Ready ||
                resource->device_generation != device_generation_) {
                return false;
            }
            const auto found = textures_.find(resource->resource_id);
            if (found == textures_.end() || found->second.device_generation != device_generation_) {
                return false;
            }
            const ImTextureID texture_id = reinterpret_cast<ImTextureID>(found->second.native.view.Get());
            if (texture_id == ImTextureID{}) return false;
            ImDrawList* const draw_list = request.behind ? ImGui::GetBackgroundDrawList()
                : request.on_top                            ? ImGui::GetForegroundDrawList()
                                                            : ImGui::GetWindowDrawList();
            if (draw_list == nullptr) return false;
            TrackLease(found->second.leases, scope, handle);
            const ImVec4 tint(
                static_cast<float>(request.tint_rgba & 0xffU) / 255.0F,
                static_cast<float>((request.tint_rgba >> 8U) & 0xffU) / 255.0F,
                static_cast<float>((request.tint_rgba >> 16U) & 0xffU) / 255.0F,
                static_cast<float>((request.tint_rgba >> 24U) & 0xffU) / 255.0F);
            const ImU32 color = ImGui::ColorConvertFloat4ToU32(tint);
            const ImVec2 origin = request.viewport_relative
                ? ImGui::GetMainViewport()->Pos : ImVec2(0.0F, 0.0F);
            if (request.rotation_degrees == 0.0F) {
                const ImVec2 minimum(origin.x + request.x, origin.y + request.y);
                const ImVec2 maximum(minimum.x + size.x, minimum.y + size.y);
                const ImVec2 uv_min(request.uv0_x, request.uv0_y);
                const ImVec2 uv_max(request.uv1_x, request.uv1_y);
                if (request.rounding > 0.0F) {
                    // A wallpaper is the shell body's own paint, so it carries the
                    // same continuous corners the veil is drawn with; sampling it
                    // square left the shell looking rectangular in game.
                    draw_list->AddImageRounded(
                        texture_id, minimum, maximum, uv_min, uv_max, color, request.rounding);
                    return true;
                }
                draw_list->AddImage(texture_id, minimum, maximum, uv_min, uv_max, color);
                return true;
            }
            const abc::PlatformUiStickerPlacement placement{
                request.x + origin.x,
                request.y + origin.y,
                size.x, size.y, request.rotation_degrees,
                request.uv0_x, request.uv0_y, request.uv1_x, request.uv1_y, 1.0F};
            const abc::PlatformUiImageQuad quad =
                abc::ComputePlatformUiImageQuad(placement);
            draw_list->AddImageQuad(texture_id,
                ImVec2(quad.x[0], quad.y[0]), ImVec2(quad.x[1], quad.y[1]),
                ImVec2(quad.x[2], quad.y[2]), ImVec2(quad.x[3], quad.y[3]),
                ImVec2(quad.u[0], quad.v[0]), ImVec2(quad.u[1], quad.v[1]),
                ImVec2(quad.u[2], quad.v[2]), ImVec2(quad.u[3], quad.v[3]), color);
            return true;
        } catch (...) {
            return false;
        }
    }

    void PrepareFont(
        abc::IPluginUiResourceRegistry& registry,
        const std::shared_ptr<abc::PluginScope>& scope,
        const abc::UiResourceHandle handle) noexcept override {
        try {
            if (scope == nullptr || !handle || !CanTouchImGui()) return;
            const auto resource = registry.ResourceState(scope, handle);
            if (!resource || resource->kind != abc::UiResourceKind::Font ||
                resource->resource_id == 0) {
                return;
            }
            const std::uint64_t resource_id = resource->resource_id;
            const auto found = fonts_.find(resource_id);
            if (found != fonts_.end()) TrackLease(found->second.leases, scope, handle);
            if (resource->state == abc::UiResourceState::Failed) {
                if (found != fonts_.end() && !found->second.failed) {
                    found->second.failed = true;
                    found->second.font = nullptr;
                    font_atlas_dirty_ = true;
                }
                return;
            }
            if (resource->state == abc::UiResourceState::Ready &&
                resource->device_generation == device_generation_ && found != fonts_.end() &&
                found->second.font != nullptr && !found->second.failed) {
                return;
            }
            if (resource->state != abc::UiResourceState::Queued &&
                resource->state != abc::UiResourceState::StaleDevice &&
                resource->state != abc::UiResourceState::Ready) {
                return;
            }
            // Copy the payload only for a new, stale, or missing atlas entry.
            auto state = registry.FontState(scope, handle);
            if (!state || state->resource.resource_id != resource_id ||
                state->resource.state == abc::UiResourceState::Failed) {
                return;
            }
            abc::UiFontRequest& request = state->request;
            if (request.encoded_bytes.empty()) return;

            if (found == fonts_.end()) {
                FontEntry entry;
                TrackLease(entry.leases, scope, handle);
                entry.bytes = std::move(request.encoded_bytes);
                entry.size_pixels = state->effective_size_pixels;
                entry.glyph_range = request.glyph_range;
                fonts_.emplace(resource_id, std::move(entry));
                font_atlas_dirty_ = true;
            } else if (found->second.bytes != request.encoded_bytes ||
                       found->second.size_pixels != state->effective_size_pixels ||
                       found->second.glyph_range != request.glyph_range ||
                       state->resource.state != abc::UiResourceState::Ready ||
                       found->second.failed) {
                found->second.bytes = std::move(request.encoded_bytes);
                found->second.size_pixels = state->effective_size_pixels;
                found->second.glyph_range = request.glyph_range;
                found->second.font = nullptr;
                found->second.failed = false;
                font_atlas_dirty_ = true;
            }
            RebuildFontAtlas(registry);
        } catch (...) {
            static_cast<void>(registry.MarkFontFailed(scope, handle));
        }
    }

    void PrepareTexture(
        abc::IPluginUiResourceRegistry& registry,
        const std::shared_ptr<abc::PluginScope>& scope,
        const abc::UiResourceHandle handle) noexcept override {
        try {
            if (scope == nullptr || !handle || !CanUploadTexture()) {
                return;
            }
            const auto resource = registry.ResourceState(scope, handle);
            if (!resource || resource->kind != abc::UiResourceKind::Texture ||
                resource->resource_id == 0) {
                return;
            }
            const std::uint64_t resource_id = resource->resource_id;
            const auto existing = textures_.find(resource_id);
            if (existing != textures_.end()) TrackLease(existing->second.leases, scope, handle);
            if (resource->state == abc::UiResourceState::Failed) {
                return;
            }

            const std::uint64_t generation = registry.DeviceGeneration();
            if (resource->state == abc::UiResourceState::Ready &&
                resource->device_generation == generation && existing != textures_.end() &&
                existing->second.device_generation == generation &&
                existing->second.Resident(ImmediateMode())) {
                return;
            }
            if (resource->state != abc::UiResourceState::Queued &&
                resource->state != abc::UiResourceState::StaleDevice &&
                resource->state != abc::UiResourceState::Ready) {
                return;
            }
            // Copy the payload only when the cache must upload or recover it.
            const auto state = registry.TextureState(scope, handle);
            if (!state || state->resource.resource_id != resource_id ||
                state->resource.state == abc::UiResourceState::Failed ||
                state->request.encoded_bytes.empty()) {
                return;
            }
            if (state->request.format != abc::UiTextureFormat::Rgba8) {
                if (state->request.format == abc::UiTextureFormat::SharedD3D12) {
                    static_cast<void>(registry.MarkTextureFailed(scope, handle));
                }
                return;
            }
            const std::uint64_t byte_size = state->request.encoded_bytes.size();
            std::vector<LeaseReference> leases;
            if (existing != textures_.end()) {
                leases = std::move(existing->second.leases);
                RetireTexture(resource_id);
            }
            ReclaimCompletedUploads();
            const auto [entry_iterator, inserted] = textures_.try_emplace(resource_id);
            static_cast<void>(inserted);
            TextureEntry& entry = entry_iterator->second;
            entry.leases = std::move(leases);
            TrackLease(entry.leases, scope, handle);
            if (byte_size == 0 || byte_size > kUiTextureCacheBudgetBytes ||
                resident_texture_bytes_ > kUiTextureCacheBudgetBytes - byte_size) {
                MarkTextureFailedForLeases(registry, resource_id, entry);
                textures_.erase(entry_iterator);
                return;
            }

            entry.device_generation = generation;
            entry.width = state->request.width;
            entry.height = state->request.height;
            if (!CreateTexture(entry, state->request)) {
                ReleaseTexture(entry);
                MarkTextureFailedForLeases(registry, resource_id, entry);
                textures_.erase(entry_iterator);
                return;
            }
            entry.byte_size = byte_size;
            resident_texture_bytes_ += byte_size + entry.upload_byte_size;
            if (!MarkTextureReadyForLeases(
                    registry, resource_id, entry, generation,
                    state->request.width, state->request.height)) {
                RetireTexture(resource_id);
            }
        } catch (...) {
            static_cast<void>(registry.MarkTextureFailed(scope, handle));
        }
    }

    void CollectGarbage(abc::IPluginUiResourceRegistry& registry) noexcept override {
        try {
            ReclaimCompletedUploads();
            const std::uint64_t resource_generation = registry.ResourceMutationGeneration();
            if (resource_generation == 0 || resource_generation != last_gc_resource_generation_) {
                for (auto iterator = textures_.begin(); iterator != textures_.end();) {
                    const std::uint64_t resource_id = iterator->first;
                    if (!PruneTextureLeases(registry, resource_id, iterator->second) &&
                        !registry.IsResourceLive(resource_id)) {
                        ++iterator;
                        RetireTexture(resource_id);
                    } else {
                        ++iterator;
                    }
                }
                for (auto iterator = fonts_.begin(); iterator != fonts_.end();) {
                    const std::uint64_t resource_id = iterator->first;
                    if (!PruneFontLeases(registry, resource_id, iterator->second) &&
                        !registry.IsResourceLive(resource_id)) {
                        retired_fonts_.push_back(std::move(iterator->second));
                        iterator = fonts_.erase(iterator);
                        font_atlas_dirty_ = true;
                    } else {
                        ++iterator;
                    }
                }
                if (registry.ResourceMutationGeneration() == resource_generation) {
                    last_gc_resource_generation_ = resource_generation;
                }
            }
            ReclaimRetiredTextures();
            RebuildFontAtlas(registry);
        } catch (...) {
        }
    }

    void OnDeviceLost() noexcept override {
        try {
            pushed_fonts_ = 0;
            device_generation_ = 0;
            last_gc_resource_generation_ = 0;
            font_atlas_dirty_ = true;
            ReleaseTextures(true);
        } catch (...) {
        }
    }

    bool OnDeviceRebuilt(const std::uint64_t device_generation) noexcept override {
        if (device_generation == 0 || !CanTouchImGui()) return false;
        device_generation_ = device_generation;
        last_gc_resource_generation_ = 0;
        // A new backend uses the atlas already configured by its host.
        // OnDeviceLost marks an existing generation dirty when rebuilding is needed.
        return true;
    }

private:
    // True while the overlay draws through the immediate context, which is the
    // whole of D3D11 submission: no queue, no fences, no descriptor heaps, and
    // therefore none of the deferral the D3D12 paths below need.
    [[nodiscard]] bool ImmediateMode() const noexcept {
        return true;
    }

    [[nodiscard]] bool CanTouchImGui() const noexcept {
        if (state_.imgui_context == nullptr ||
            ImGui::GetCurrentContext() != state_.imgui_context) {
            return false;
        }
        // Direct3D11 only: the device is initialised through the immediate context, so
        // there is no descriptor heap on this path.
        return native_.initialized && native_.device != nullptr;
    }

    [[nodiscard]] bool CanUploadTexture() const noexcept {
        // D3D11 uploads straight through the immediate context, so there is no
        // command list or descriptor heap to reserve before the copy.
        return CanTouchImGui() && native_.device != nullptr;
    }

    [[nodiscard]] bool CanRebuildFontAtlas() const noexcept {
        // Direct3D11 submits through the immediate context, so no frame can still be
        // holding the old atlas: there is nothing in flight to wait for.
        return CanTouchImGui();
    }

    static void TrackLease(
        std::vector<LeaseReference>& leases,
        const std::shared_ptr<abc::PluginScope>& scope,
        const abc::UiResourceHandle handle) {
        const auto found = std::find_if(
            leases.begin(), leases.end(), [handle](const LeaseReference& lease) {
                return lease.handle == handle;
            });
        if (found != leases.end()) {
            found->scope = scope;
            return;
        }
        leases.push_back({scope, handle});
    }

    template <typename IsLive>
    [[nodiscard]] static bool PruneLeases(
        std::vector<LeaseReference>& leases, IsLive&& is_live) {
        const auto stale = std::remove_if(
            leases.begin(), leases.end(), [&is_live](const LeaseReference& lease) {
                return !is_live(lease);
            });
        leases.erase(stale, leases.end());
        return !leases.empty();
    }

    [[nodiscard]] bool PruneFontLeases(
        abc::IPluginUiResourceRegistry& registry,
        const std::uint64_t resource_id,
        FontEntry& entry) {
        return PruneLeases(entry.leases, [&registry, resource_id](const LeaseReference& lease) {
            const auto scope = lease.scope.lock();
            if (scope == nullptr) return false;
            const auto resource = registry.ResourceState(scope, lease.handle);
            return resource && resource->kind == abc::UiResourceKind::Font &&
                resource->resource_id == resource_id;
        });
    }

    [[nodiscard]] bool PruneTextureLeases(
        abc::IPluginUiResourceRegistry& registry,
        const std::uint64_t resource_id,
        TextureEntry& entry) {
        return PruneLeases(entry.leases, [&registry, resource_id](const LeaseReference& lease) {
            const auto scope = lease.scope.lock();
            if (scope == nullptr) return false;
            const auto resource = registry.ResourceState(scope, lease.handle);
            return resource && resource->kind == abc::UiResourceKind::Texture &&
                resource->resource_id == resource_id;
        });
    }

    void MarkFontFailedForLeases(
        abc::IPluginUiResourceRegistry& registry,
        const std::uint64_t resource_id,
        FontEntry& entry) {
        static_cast<void>(PruneFontLeases(registry, resource_id, entry));
        for (const LeaseReference& lease : entry.leases) {
            const auto scope = lease.scope.lock();
            if (scope != nullptr) {
                static_cast<void>(registry.MarkFontFailed(scope, lease.handle));
            }
        }
    }

    void MarkFontReadyForLeases(
        abc::IPluginUiResourceRegistry& registry,
        const std::uint64_t resource_id,
        FontEntry& entry,
        const std::uint64_t generation) {
        static_cast<void>(PruneFontLeases(registry, resource_id, entry));
        for (const LeaseReference& lease : entry.leases) {
            const auto scope = lease.scope.lock();
            if (scope != nullptr) {
                static_cast<void>(registry.MarkFontReady(scope, lease.handle, generation));
            }
        }
    }

    void MarkTextureFailedForLeases(
        abc::IPluginUiResourceRegistry& registry,
        const std::uint64_t resource_id,
        TextureEntry& entry) {
        static_cast<void>(PruneTextureLeases(registry, resource_id, entry));
        for (const LeaseReference& lease : entry.leases) {
            const auto scope = lease.scope.lock();
            if (scope != nullptr) {
                static_cast<void>(registry.MarkTextureFailed(scope, lease.handle));
            }
        }
    }

    [[nodiscard]] bool MarkTextureReadyForLeases(
        abc::IPluginUiResourceRegistry& registry,
        const std::uint64_t resource_id,
        TextureEntry& entry,
        const std::uint64_t generation,
        const std::uint32_t width,
        const std::uint32_t height) {
        static_cast<void>(PruneTextureLeases(registry, resource_id, entry));
        bool marked{};
        for (const LeaseReference& lease : entry.leases) {
            const auto scope = lease.scope.lock();
            if (scope != nullptr) {
                marked = registry.MarkTextureReady(
                    scope, lease.handle, generation, width, height) || marked;
            }
        }
        return marked;
    }

    // Creates an immutable texture directly from the decoded pixels. There is
    // no staging resource to account for, no copy to record and no fence to
    // wait on before the view can be drawn with.
    [[nodiscard]] bool CreateTextureD3D11(
        TextureEntry& entry, const abc::UiTextureRequest& request) noexcept {
        if (!dx11::CreateTexture(native_.device, entry.native, request)) return false;
        entry.upload_byte_size = 0;
        return true;
    }

    [[nodiscard]] bool CreateTexture(
        TextureEntry& entry, const abc::UiTextureRequest& request) noexcept {
        if (request.width == 0 || request.height == 0 || request.encoded_bytes.empty() ||
            static_cast<std::uint64_t>(request.width) * request.height * 4U !=
                request.encoded_bytes.size()) {
            return false;
        }
        // Direct3D11 is the only API this build targets, so the immediate path is
        // the whole of texture creation.  The D3D12 staging-buffer upload, resource
        // barrier and descriptor-heap SV that used to follow is gone with the API.
        return CreateTextureD3D11(entry, request);
    }

    void RebuildFontAtlas(abc::IPluginUiResourceRegistry& registry) noexcept {
        // ImGui invalidates the prior atlas and releases its descriptor while
        // rebuilding. Defer that mutation until every submitted frame that
        // could reference the old atlas has reached the shared fence.
        if (!font_atlas_dirty_ || !CanRebuildFontAtlas()) return;

        ImGuiIO& io = ImGui::GetIO();
        ImGui_ImplDX11_InvalidateDeviceObjects();
        const float previous_scale = io.FontGlobalScale;
        static_cast<void>(ConfigurePlatformUiFontAtlasFromMemory(state_.root));
        if (std::isfinite(previous_scale) && previous_scale > 0.0f)
            static_cast<void>(ApplyPlatformUiFontScale(previous_scale));
        bool device_objects_ready = true;
        for (auto& [resource_id, entry] : fonts_) {
            entry.font = nullptr;
            if (!registry.IsResourceLive(resource_id) || entry.failed || entry.bytes.empty() ||
                !IsUsableDimension(entry.size_pixels)) {
                continue;
            }
            ImFontConfig configuration;
            configuration.FontDataOwnedByAtlas = false;
            entry.font = io.Fonts->AddFontFromMemoryTTF(
                entry.bytes.data(), static_cast<int>(entry.bytes.size()), entry.size_pixels,
                &configuration, GlyphRangeFor(*io.Fonts, entry.glyph_range));
            if (entry.font == nullptr) {
                entry.failed = true;
                MarkFontFailedForLeases(registry, resource_id, entry);
            } else {
                entry.failed = false;
            }
        }
        const bool created = ImGui_ImplDX11_CreateDeviceObjects();
        if (!created) device_objects_ready = false;
        if (device_objects_ready) {
            // Pixel data is redundant after upload. The retained font inputs
            // still allow the next device generation to rebuild the atlas.
            io.Fonts->ClearTexData();
            const std::uint64_t generation = registry.DeviceGeneration();
            device_generation_ = generation;
            for (auto& [resource_id, entry] : fonts_) {
                if (entry.font != nullptr && !entry.failed) {
                    MarkFontReadyForLeases(registry, resource_id, entry, generation);
                }
            }
        } else {
            for (auto& [resource_id, entry] : fonts_) {
                if (!entry.failed) {
                    MarkFontFailedForLeases(registry, resource_id, entry);
                    entry.failed = true;
                    entry.font = nullptr;
                }
            }
        }
        retired_fonts_.clear();
        font_atlas_dirty_ = false;
    }

    [[nodiscard]] bool IsFenceComplete(const TextureEntry& entry) const noexcept {
        // D3D11 has no submission fence: the immediate context has already finished
        // the copy by the time the call returns.
        static_cast<void>(entry);
        return true;
    }

    [[nodiscard]] bool IsUploadFenceComplete(const TextureEntry& entry) const noexcept {
        static_cast<void>(entry);
        return true;
    }

    void ReleaseResidentBytes(const std::uint64_t byte_size) noexcept {
        if (resident_texture_bytes_ >= byte_size) resident_texture_bytes_ -= byte_size;
        else resident_texture_bytes_ = 0;
    }

    void ReleaseUpload(TextureEntry& entry) noexcept {
        ReleaseResidentBytes(entry.upload_byte_size);
        entry.upload_byte_size = 0;
    }

    void ReclaimCompletedUploads() noexcept {
        const auto reclaim = [this](TextureEntry& entry) {
            // D3D11 has no staging resource, so there is never a pending upload to
            // wait on; the accounting call is kept because it is the single place
            // resident_texture_bytes_ is credited back.
            if (IsUploadFenceComplete(entry)) ReleaseUpload(entry);
        };
        for (auto& [resource_id, entry] : textures_) {
            static_cast<void>(resource_id);
            reclaim(entry);
        }
        for (TextureEntry& entry : retired_textures_) reclaim(entry);
    }

    void RetireTexture(const std::uint64_t resource_id) noexcept {
        const auto found = textures_.find(resource_id);
        if (found == textures_.end()) return;
        if (IsFenceComplete(found->second)) {
            ReleaseTexture(found->second);
        } else {
            retired_textures_.push_back(std::move(found->second));
        }
        textures_.erase(found);
    }

    void ReclaimRetiredTextures() noexcept {
        for (auto iterator = retired_textures_.begin(); iterator != retired_textures_.end();) {
            if (IsUploadFenceComplete(*iterator)) {
                ReleaseUpload(*iterator);
            }
            if (IsFenceComplete(*iterator)) {
                ReleaseTexture(*iterator);
                iterator = retired_textures_.erase(iterator);
            } else {
                ++iterator;
            }
        }
    }

    void ReleaseTextures(const bool force) noexcept {
        if (!force) {
            for (auto iterator = textures_.begin(); iterator != textures_.end();) {
                if (IsFenceComplete(iterator->second)) {
                    ReleaseTexture(iterator->second);
                    iterator = textures_.erase(iterator);
                } else {
                    ++iterator;
                }
            }
            ReclaimRetiredTextures();
            return;
        }
        for (auto& [resource_id, entry] : textures_) {
            static_cast<void>(resource_id);
            ReleaseTexture(entry);
        }
        textures_.clear();
        for (TextureEntry& entry : retired_textures_) {
            ReleaseTexture(entry);
        }
        retired_textures_.clear();
        resident_texture_bytes_ = 0;
    }

    void ReleaseTexture(TextureEntry& entry) noexcept {
        entry.native.view.Reset();
        entry.native.texture.Reset();
        ReleaseUpload(entry);
        ReleaseResidentBytes(entry.byte_size);
        entry.byte_size = 0;
    }

    EmbeddedState& state_;
    RenderState& native_;
    std::unordered_map<std::uint64_t, TextureEntry> textures_;
    std::vector<TextureEntry> retired_textures_;
    std::unordered_map<std::uint64_t, FontEntry> fonts_;
    std::vector<FontEntry> retired_fonts_;
    std::uint64_t resident_texture_bytes_{};
    std::uint64_t device_generation_{};
    std::uint64_t last_gc_resource_generation_{};
    std::size_t pushed_fonts_{};
    bool font_atlas_dirty_{};
};

}  // namespace

std::shared_ptr<abc::UiResourceRenderBackend>
CreateDx11UiResourceRenderBackend(EmbeddedState& state, RenderState& native) noexcept {
    try {
        return std::make_shared<EmbeddedUiResourceRenderBackend>(state, native);
    } catch (...) {
        return {};
    }
}

} // namespace render::dx11
ABC_NAMESPACE_END
