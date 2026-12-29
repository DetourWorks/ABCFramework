#include <abc/standalone_ui_resource_render_backend.hpp>

#include <abc/platform_ui_layout.hpp>
#include <abc/product_ui_resource_render_backend.hpp>
#include <abc/plugin_ui_contracts.hpp>

#include <d3d11.h>
#include <imgui.h>
#include <wrl/client.h>

#include <algorithm>
#include <cmath>
#include <cstdint>
#include <memory>
#include <unordered_map>
#include <utility>
#include <vector>

ABC_NAMESPACE_BEGIN
namespace {

constexpr std::uint64_t kStandaloneTextureBudgetBytes = 128ULL * 1024ULL * 1024ULL;

[[nodiscard]] bool IsUsableDimension(const float value) noexcept {
    return std::isfinite(value) && value > 0.0F;
}

[[nodiscard]] ImVec4 TintColor(const std::uint32_t tint_rgba) noexcept {
    return ImVec4(
        static_cast<float>(tint_rgba & 0xffU) / 255.0F,
        static_cast<float>((tint_rgba >> 8U) & 0xffU) / 255.0F,
        static_cast<float>((tint_rgba >> 16U) & 0xffU) / 255.0F,
        static_cast<float>((tint_rgba >> 24U) & 0xffU) / 255.0F);
}

struct LeaseReference final {
    std::weak_ptr<PluginScope> scope;
    UiResourceHandle handle;
};

struct TextureEntry final {
    std::vector<LeaseReference> leases;
    Microsoft::WRL::ComPtr<ID3D11Texture2D> texture;
    Microsoft::WRL::ComPtr<ID3D11ShaderResourceView> view;
    std::uint64_t byte_size{};
    std::uint64_t device_generation{};
    std::uint32_t width{};
    std::uint32_t height{};
};

// Mirrors the Direct3D11 texture half of the embedded backend. Everything runs
// on the standalone window thread under the plugin mutex, and the immediate
// context finishes each upload before CreateTexture2D returns, so there are no
// fences or deferred releases to track.
template<class Backend, class Registry>
class StandaloneUiResourceRenderBackend final : public Backend {
public:
    StandaloneUiResourceRenderBackend(ID3D11Device* device, ImGuiContext* context) noexcept
        : device_(device), imgui_context_(context) {}

    ~StandaloneUiResourceRenderBackend() override { ReleaseTextures(); }

    bool PushFont(
        Registry&, const std::shared_ptr<PluginScope>&, UiResourceHandle) noexcept override {
        return false;
    }

    bool PopFont() noexcept override { return false; }

    bool DrawTexture(
        Registry& registry, const std::shared_ptr<PluginScope>& scope,
        const UiResourceHandle handle, const float width, const float height,
        const std::uint32_t tint_rgba) noexcept override {
        try {
            TextureEntry* const entry = DrawableEntry(registry, scope, handle);
            if (entry == nullptr) return false;
            const float resolved_width = IsUsableDimension(width)
                ? width : static_cast<float>(entry->width);
            const float resolved_height = IsUsableDimension(height)
                ? height : static_cast<float>(entry->height);
            if (!IsUsableDimension(resolved_width) || !IsUsableDimension(resolved_height)) return false;
            TrackLease(entry->leases, scope, handle);
            ImGui::ImageWithBg(
                reinterpret_cast<ImTextureID>(entry->view.Get()),
                ImVec2(resolved_width, resolved_height), ImVec2(0.0F, 0.0F),
                ImVec2(1.0F, 1.0F), ImVec4(0.0F, 0.0F, 0.0F, 0.0F), TintColor(tint_rgba));
            return true;
        } catch (...) {
            return false;
        }
    }

    bool DrawTextureEx(
        Registry& registry, const std::shared_ptr<PluginScope>& scope,
        const UiResourceHandle handle, const UiTextureDrawRequest& request) noexcept override {
        try {
            const ImVec2 size(request.width, request.height);
            if (!IsUsableDimension(size.x) || !IsUsableDimension(size.y)) return false;
            TextureEntry* const entry = DrawableEntry(registry, scope, handle);
            if (entry == nullptr) return false;
            ImDrawList* const draw_list = request.behind ? ImGui::GetBackgroundDrawList()
                : request.on_top                            ? ImGui::GetForegroundDrawList()
                                                            : ImGui::GetWindowDrawList();
            if (draw_list == nullptr) return false;
            TrackLease(entry->leases, scope, handle);
            const ImTextureID texture_id = reinterpret_cast<ImTextureID>(entry->view.Get());
            const ImU32 color = ImGui::ColorConvertFloat4ToU32(TintColor(request.tint_rgba));
            const ImVec2 origin = request.viewport_relative
                ? ImGui::GetMainViewport()->Pos : ImVec2(0.0F, 0.0F);
            if (request.rotation_degrees == 0.0F) {
                const ImVec2 minimum(origin.x + request.x, origin.y + request.y);
                const ImVec2 maximum(minimum.x + size.x, minimum.y + size.y);
                const ImVec2 uv_min(request.uv0_x, request.uv0_y);
                const ImVec2 uv_max(request.uv1_x, request.uv1_y);
                if (request.rounding > 0.0F) {
                    draw_list->AddImageRounded(
                        texture_id, minimum, maximum, uv_min, uv_max, color, request.rounding);
                } else {
                    draw_list->AddImage(texture_id, minimum, maximum, uv_min, uv_max, color);
                }
                return true;
            }
            const PlatformUiStickerPlacement placement{
                origin.x + request.x, origin.y + request.y, size.x, size.y, request.rotation_degrees,
                request.uv0_x, request.uv0_y, request.uv1_x, request.uv1_y, 1.0F};
            const PlatformUiImageQuad quad = ComputePlatformUiImageQuad(placement);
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

    bool SupportsFontAtlas() const noexcept override { return false; }

    void PrepareFont(
        Registry&, const std::shared_ptr<PluginScope>&, UiResourceHandle) noexcept override {}

    void PrepareTexture(
        Registry& registry, const std::shared_ptr<PluginScope>& scope,
        const UiResourceHandle handle) noexcept override {
        try {
            if (scope == nullptr || !handle || !CanTouchDevice()) return;
            const std::uint64_t generation = device_generation_;
            if (generation == 0 || generation != registry.DeviceGeneration()) return;
            const auto resource = registry.ResourceState(scope, handle);
            if (!resource || resource->kind != UiResourceKind::Texture || resource->resource_id == 0) {
                return;
            }
            const std::uint64_t resource_id = resource->resource_id;
            const auto existing = textures_.find(resource_id);
            if (existing != textures_.end()) TrackLease(existing->second.leases, scope, handle);
            if (resource->state == UiResourceState::Failed) return;

            if (resource->state == UiResourceState::Ready &&
                resource->device_generation == generation && existing != textures_.end() &&
                existing->second.device_generation == generation && existing->second.view != nullptr) {
                return;
            }
            if (resource->state != UiResourceState::Queued &&
                resource->state != UiResourceState::StaleDevice &&
                resource->state != UiResourceState::Ready) {
                return;
            }
            const auto state = registry.TextureState(scope, handle);
            if (!state || state->resource.resource_id != resource_id ||
                state->resource.state == UiResourceState::Failed ||
                state->request.format != UiTextureFormat::Rgba8 ||
                state->request.encoded_bytes.empty()) {
                return;
            }
            const std::uint64_t byte_size = state->request.encoded_bytes.size();
            std::vector<LeaseReference> leases;
            if (existing != textures_.end()) {
                leases = std::move(existing->second.leases);
                ReleaseEntry(existing->second);
                textures_.erase(existing);
            }
            TextureEntry entry;
            entry.leases = std::move(leases);
            TrackLease(entry.leases, scope, handle);
            if (byte_size > kStandaloneTextureBudgetBytes ||
                resident_bytes_ > kStandaloneTextureBudgetBytes - byte_size ||
                !CreateTexture(entry, state->request)) {
                MarkFailed(registry, resource_id, entry);
                return;
            }
            entry.byte_size = byte_size;
            entry.device_generation = generation;
            entry.width = state->request.width;
            entry.height = state->request.height;
            resident_bytes_ += byte_size;
            if (!MarkReady(registry, resource_id, entry, generation)) {
                ReleaseEntry(entry);
                return;
            }
            textures_.insert_or_assign(resource_id, std::move(entry));
        } catch (...) {
            static_cast<void>(registry.MarkTextureFailed(scope, handle));
        }
    }

    void CollectGarbage(Registry& registry) noexcept override {
        try {
            const auto generation = registry.ResourceMutationGeneration();
            if (generation && generation == last_gc_generation_) return;
            for (auto iterator = textures_.begin(); iterator != textures_.end();) {
                if (!PruneLeases(registry, iterator->first, iterator->second) &&
                    !registry.IsResourceLive(iterator->first)) {
                    ReleaseEntry(iterator->second);
                    iterator = textures_.erase(iterator);
                } else {
                    ++iterator;
                }
            }
            last_gc_generation_ = generation;
        } catch (...) {
        }
    }

    void OnDeviceLost() noexcept override {
        device_generation_ = 0;
        ReleaseTextures();
    }

    bool OnDeviceRebuilt(const std::uint64_t device_generation) noexcept override {
        if (device_generation == 0 || !CanTouchDevice()) return false;
        device_generation_ = device_generation;
        last_gc_generation_ = 0;
        return true;
    }

private:
    [[nodiscard]] bool CanTouchDevice() const noexcept {
        return device_ != nullptr && imgui_context_ != nullptr &&
            ImGui::GetCurrentContext() == imgui_context_;
    }

    [[nodiscard]] TextureEntry* DrawableEntry(
        abc::IPluginUiResourceRegistry& registry, const std::shared_ptr<PluginScope>& scope,
        const UiResourceHandle handle) noexcept {
        if (scope == nullptr || !handle || !CanTouchDevice()) return nullptr;
        const auto resource = registry.ResourceState(scope, handle);
        if (!resource || resource->kind != UiResourceKind::Texture || resource->resource_id == 0 ||
            resource->state != UiResourceState::Ready ||
            resource->device_generation != device_generation_) {
            return nullptr;
        }
        const auto found = textures_.find(resource->resource_id);
        if (found == textures_.end() || found->second.view == nullptr ||
            found->second.device_generation != device_generation_) {
            return nullptr;
        }
        return &found->second;
    }

    static void TrackLease(
        std::vector<LeaseReference>& leases, const std::shared_ptr<PluginScope>& scope,
        const UiResourceHandle handle) {
        const auto found = std::find_if(leases.begin(), leases.end(),
            [handle](const LeaseReference& lease) { return lease.handle == handle; });
        if (found != leases.end()) {
            found->scope = scope;
            return;
        }
        leases.push_back({scope, handle});
    }

    [[nodiscard]] static bool PruneLeases(
        abc::IPluginUiResourceRegistry& registry, const std::uint64_t resource_id, TextureEntry& entry) {
        const auto stale = std::remove_if(entry.leases.begin(), entry.leases.end(),
            [&registry, resource_id](const LeaseReference& lease) {
                const auto scope = lease.scope.lock();
                if (scope == nullptr) return true;
                const auto resource = registry.ResourceState(scope, lease.handle);
                return !(resource && resource->kind == UiResourceKind::Texture &&
                    resource->resource_id == resource_id);
            });
        entry.leases.erase(stale, entry.leases.end());
        return !entry.leases.empty();
    }

    static void MarkFailed(
        abc::IPluginUiResourceRegistry& registry, const std::uint64_t resource_id, TextureEntry& entry) {
        static_cast<void>(PruneLeases(registry, resource_id, entry));
        for (const LeaseReference& lease : entry.leases) {
            if (const auto scope = lease.scope.lock()) {
                static_cast<void>(registry.MarkTextureFailed(scope, lease.handle));
            }
        }
    }

    [[nodiscard]] static bool MarkReady(
        abc::IPluginUiResourceRegistry& registry, const std::uint64_t resource_id, TextureEntry& entry,
        const std::uint64_t generation) {
        static_cast<void>(PruneLeases(registry, resource_id, entry));
        bool marked{};
        for (const LeaseReference& lease : entry.leases) {
            if (const auto scope = lease.scope.lock()) {
                marked = registry.MarkTextureReady(
                    scope, lease.handle, generation, entry.width, entry.height) || marked;
            }
        }
        return marked;
    }

    [[nodiscard]] bool CreateTexture(TextureEntry& entry, const UiTextureRequest& request) noexcept {
        if (request.width == 0 || request.height == 0 ||
            static_cast<std::uint64_t>(request.width) * request.height * 4U !=
                request.encoded_bytes.size()) {
            return false;
        }
        D3D11_TEXTURE2D_DESC description{};
        description.Width = request.width;
        description.Height = request.height;
        description.MipLevels = 1;
        description.ArraySize = 1;
        description.Format = DXGI_FORMAT_R8G8B8A8_UNORM;
        description.SampleDesc.Count = 1;
        description.Usage = D3D11_USAGE_IMMUTABLE;
        description.BindFlags = D3D11_BIND_SHADER_RESOURCE;
        D3D11_SUBRESOURCE_DATA data{};
        data.pSysMem = request.encoded_bytes.data();
        data.SysMemPitch = request.width * 4U;
        if (FAILED(device_->CreateTexture2D(
                &description, &data, entry.texture.ReleaseAndGetAddressOf()))) {
            return false;
        }
        D3D11_SHADER_RESOURCE_VIEW_DESC view{};
        view.Format = DXGI_FORMAT_R8G8B8A8_UNORM;
        view.ViewDimension = D3D11_SRV_DIMENSION_TEXTURE2D;
        view.Texture2D.MipLevels = 1;
        if (FAILED(device_->CreateShaderResourceView(
                entry.texture.Get(), &view, entry.view.ReleaseAndGetAddressOf()))) {
            entry.texture.Reset();
            return false;
        }
        return true;
    }

    void ReleaseEntry(TextureEntry& entry) noexcept {
        entry.view.Reset();
        entry.texture.Reset();
        resident_bytes_ = resident_bytes_ >= entry.byte_size ? resident_bytes_ - entry.byte_size : 0;
        entry.byte_size = 0;
    }

    void ReleaseTextures() noexcept {
        for (auto& [resource_id, entry] : textures_) {
            static_cast<void>(resource_id);
            entry.view.Reset();
            entry.texture.Reset();
        }
        textures_.clear();
        resident_bytes_ = 0;
    }

    ID3D11Device* device_{};
    ImGuiContext* imgui_context_{};
    std::unordered_map<std::uint64_t, TextureEntry> textures_;
    std::uint64_t resident_bytes_{};
    std::uint64_t device_generation_{};
    std::uint64_t last_gc_generation_{};
};

template<class Backend, class Registry>
std::shared_ptr<Backend> CreateBackend(ID3D11Device* device, ImGuiContext* context) noexcept {
    if (device == nullptr || context == nullptr) return {};
    try {
        return std::make_shared<StandaloneUiResourceRenderBackend<Backend, Registry>>(device, context);
    } catch (...) {
        return {};
    }
}

}  // namespace

std::shared_ptr<UiResourceRenderBackend>
CreateStandaloneUiResourceRenderBackend(ID3D11Device* device, ImGuiContext* context) noexcept {
    return CreateBackend<UiResourceRenderBackend, IPluginUiResourceRegistry>(device, context);
}

std::shared_ptr<product::UiResourceRenderBackend>
product::CreateStandaloneUiResourceRenderBackend(ID3D11Device* device, ImGuiContext* context) noexcept {
    return CreateBackend<product::UiResourceRenderBackend, UiResourceRegistry>(device, context);
}

ABC_NAMESPACE_END
