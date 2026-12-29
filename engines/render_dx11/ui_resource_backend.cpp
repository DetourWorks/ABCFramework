#include <abc/render/dx11/ui_resource_backend.hpp>
#include <abc/render/embedded_host.hpp>
#include <abc/render/embedded_fonts.hpp>
#include <abc/dx11_font_upload.hpp>
#include <abc/platform_ui_layout.hpp>

#include <imgui.h>

#include <wrl/client.h>

#include <algorithm>
#include <chrono>
#include <cmath>
#include <cstddef>
#include <cstdint>
#include <cstring>
#include <future>
#include <limits>
#include <memory>
#include <new>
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

class FontTexture final : public EmbeddedFontTexture {
public:
    explicit FontTexture(ID3D11Device* device) : single_threaded_(
        (device->GetCreationFlags() & D3D11_CREATE_DEVICE_SINGLETHREADED) != 0) {
        if (!single_threaded_) device_ = device;
    }

    bool Upload(ImFontAtlas& atlas) noexcept override {
        // Keep small atlases on the single-transfer path. Larger ones must
        // fit beside the current texture without another full RGBA bitmap.
        constexpr std::size_t kDirectBytes = 16u * 1024 * 1024;
        if (static_cast<std::size_t>(atlas.TexWidth) * atlas.TexHeight * 4 <= kDirectBytes) {
            if (!detail::PrepareFontPixels(atlas)) return false;
            if (single_threaded_) {
                rgba_.reset(std::exchange(atlas.TexPixelsRGBA32, nullptr));
                return true;
            }
            const bool ok = CreateRgbaTexture(device_.Get(), image_, atlas.TexWidth,
                atlas.TexHeight, atlas.TexPixelsRGBA32);
            atlas.ClearTexData();
            return ok;
        }
        strip_.reset(new (std::nothrow) unsigned int[detail::kFontStripPixels]);
        if (!strip_) return false;
        upload_.reset(std::exchange(atlas.TexPixelsAlpha8, nullptr));
        atlas.ClearTexData();
        return single_threaded_ || detail::AllocateFontTexture(*device_.Get(), atlas.TexWidth, atlas.TexHeight, image_.texture);
    }

    BindResult Bind(EmbeddedState& state, ImFontAtlas& atlas) noexcept override {
        if (rgba_) {
            auto& native = *static_cast<RenderState*>(state.backend->Data(EmbeddedRenderApi::D3D11));
            if (!CreateRgbaTexture(native.device, image_, atlas.TexWidth, atlas.TexHeight, rgba_.get()))
                return BindResult::Failed;
        }
        if (upload_) {
            auto& native = *static_cast<RenderState*>(
                state.backend->Data(EmbeddedRenderApi::D3D11));
            const auto deadline = std::chrono::steady_clock::now() + std::chrono::milliseconds(2);
            const auto width = static_cast<UINT>(atlas.TexWidth);
            const auto height = static_cast<UINT>(atlas.TexHeight);
            if (!image_.texture && !detail::AllocateFontTexture(*native.device, width, height, image_.texture))
                return BindResult::Failed;
            do {
                uploaded_rows_ = detail::UploadFontStrip(*native.context, *image_.texture.Get(),
                    upload_.get(), strip_.get(), width, height, uploaded_rows_);
            } while (uploaded_rows_ < height && std::chrono::steady_clock::now() < deadline);
            if (uploaded_rows_ < height) return BindResult::Pending;
            if (FAILED(native.device->CreateShaderResourceView(image_.texture.Get(), nullptr, &image_.view)))
                return BindResult::Failed;
        }
        atlas.SetTexID(reinterpret_cast<ImTextureID>(image_.view.Get()));
        return BindResult::Ready;
    }

    void FinishUpload(EmbeddedState& state) noexcept override {
        strip_.reset();
        rgba_.reset();
        if (!upload_) return;
        // Reclaim the packed bitmap away from Render even when a resize,
        // cancellation or device replacement interrupts the strip upload.
#ifdef IMGUI_DISABLE_DEBUG_TOOLS
        try {
            state.font_raster = std::async(std::launch::async,
                [pixels = std::move(upload_)]() mutable { pixels.reset(); });
        } catch (...) {
            // The task capture owns the pixels even if dispatch fails.
        }
#else
        upload_.reset();
#endif
    }

    void Release(EmbeddedState&) noexcept override {
        if (single_threaded_) image_ = {};
    }
private:
    std::unique_ptr<unsigned int[]> strip_;
    std::unique_ptr<unsigned int, decltype(&ImGui::MemFree)> rgba_{nullptr, &ImGui::MemFree};
    bool single_threaded_{};
    UINT uploaded_rows_{};
    std::unique_ptr<unsigned char, decltype(&ImGui::MemFree)> upload_{nullptr, &ImGui::MemFree};
    Microsoft::WRL::ComPtr<ID3D11Device> device_;
    Texture image_;
};

struct LeaseReference final {
    std::weak_ptr<abc::PluginScope> scope;
    abc::UiResourceHandle handle;
};

struct TextureEntry final {
    std::vector<LeaseReference> leases;
    Texture native;
    std::uint64_t byte_size{};
    std::uint64_t device_generation{};
    std::uint32_t width{};
    std::uint32_t height{};
};

class EmbeddedUiResourceRenderBackend final : public abc::UiResourceRenderBackend {
public:
    EmbeddedUiResourceRenderBackend(EmbeddedState& state, RenderState& native) noexcept
        : state_(state), native_(native) {}

    ~EmbeddedUiResourceRenderBackend() override {
        fonts_.DeviceLost(state_);
    }

    bool PushFont(
        abc::IPluginUiResourceRegistry& registry,
        const std::shared_ptr<abc::PluginScope>& scope,
        const abc::UiResourceHandle handle) noexcept override {
        try {
            if (scope == nullptr || !handle || !CanTouchImGui()) return false;
            const auto resource = registry.ResourceState(scope, handle);
            if (!resource || resource->kind != abc::UiResourceKind::Font ||
                resource->resource_id == 0 || resource->state != abc::UiResourceState::Ready ||
                resource->device_generation != device_generation_) {
                return false;
            }
            auto* font = fonts_.Find(resource->resource_id);
            if (!font) return false;
            ImGui::PushFont(font);
            ++pushed_fonts_;
            return true;
        } catch (...) {
            return false;
        }
    }

    bool PopFont() noexcept override {
        try {
            if (pushed_fonts_ == 0 || !CanTouchImGui()) return false;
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
            if (scope == nullptr || !handle || !CanTouchImGui()) return false;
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
            if (scope == nullptr || !handle || !CanTouchImGui()) return false;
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
        if (scope && handle && CanTouchImGui()) {
            fonts_.Prepare(registry, scope, handle, device_generation_);
        }
    }

    void PrepareTexture(
        abc::IPluginUiResourceRegistry& registry,
        const std::shared_ptr<abc::PluginScope>& scope,
        const abc::UiResourceHandle handle) noexcept override {
        try {
            if (scope == nullptr || !handle || !CanTouchImGui()) {
                return;
            }
            const std::uint64_t generation = device_generation_;
            if (generation == 0 || generation != registry.DeviceGeneration()) return;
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

            if (resource->state == abc::UiResourceState::Ready &&
                resource->device_generation == generation && existing != textures_.end() &&
                existing->second.device_generation == generation &&
                existing->second.native.view != nullptr) {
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
                MarkTextureFailedForLeases(registry, resource_id, entry);
                textures_.erase(entry_iterator);
                return;
            }
            entry.byte_size = byte_size;
            resident_texture_bytes_ += byte_size;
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
                fonts_.RequestCollection();
                if (registry.ResourceMutationGeneration() == resource_generation) {
                    last_gc_resource_generation_ = resource_generation;
                }
            }
        } catch (...) {
        }
    }

    void OnDeviceLost() noexcept override {
        try {
            pushed_fonts_ = 0;
            device_generation_ = 0;
            last_gc_resource_generation_ = 0;
            fonts_.DeviceLost(state_);
            textures_.clear();
            resident_texture_bytes_ = 0;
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
    [[nodiscard]] bool CanTouchImGui() const noexcept {
        if (state_.imgui_context == nullptr ||
            ImGui::GetCurrentContext() != state_.imgui_context) {
            return false;
        }
        // Direct3D11 only: the device is initialised through the immediate context, so
        // there is no descriptor heap on this path.
        return native_.initialized && native_.device != nullptr;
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

    [[nodiscard]] bool CreateTexture(
        TextureEntry& entry, const abc::UiTextureRequest& request) noexcept {
        if (request.width == 0 || request.height == 0 || request.encoded_bytes.empty() ||
            static_cast<std::uint64_t>(request.width) * request.height * 4U !=
                request.encoded_bytes.size()) {
            return false;
        }
        return dx11::CreateTexture(native_.device, entry.native, request);
    }

    void CommitFontAtlas(abc::IPluginUiResourceRegistry& registry) noexcept override {
        if (!fonts_.Pending() || !device_generation_ || !CanTouchImGui()) return;
        fonts_.Commit(state_, registry, device_generation_, [this] {
            return std::make_unique<FontTexture>(native_.device);
        });
    }

    // D3D11 owns immutable textures through COM. No upload heap or fence
    // remains to poll after creation, so stable frames need no cache walk.
    void RetireTexture(const std::uint64_t resource_id) noexcept {
        const auto found = textures_.find(resource_id);
        if (found == textures_.end()) return;
        resident_texture_bytes_ -= found->second.byte_size;
        textures_.erase(found);
    }

    EmbeddedState& state_;
    RenderState& native_;
    std::unordered_map<std::uint64_t, TextureEntry> textures_;
    EmbeddedFonts fonts_;
    std::uint64_t resident_texture_bytes_{};
    std::uint64_t device_generation_{};
    std::uint64_t last_gc_resource_generation_{};
    std::size_t pushed_fonts_{};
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
