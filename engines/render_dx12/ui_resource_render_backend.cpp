#include <abc/render/dx12/backend.hpp>

#include <abc/render/dx12/renderer.hpp>
#include <abc/render/dx12/ui_resource_backend.hpp>
#include <abc/render/dx12/gpu_texture_readback.hpp>

#include <abc/platform_ui_layout.hpp>
#include <abc/render/embedded_fonts.hpp>
#include <abc/plugin_ui_contracts.hpp>

#include <imgui.h>

#include <algorithm>
#include <atomic>
#include <cmath>
#include <cstddef>
#include <cstdint>
#include <limits>
#include <memory>
#include <unordered_map>
#include <utility>
#include <vector>

ABC_NAMESPACE_BEGIN
namespace render::dx12 {
namespace {

constexpr std::uint64_t kUiTextureCacheBudgetBytes = 128ULL * 1024ULL * 1024ULL;

[[nodiscard]] bool IsUsableDimension(const float value) noexcept {
    return std::isfinite(value) && value > 0.0F;
}

class FontTexture final : public EmbeddedFontTexture {
public:
    explicit FontTexture(ID3D12Device* device) : device_(device) {}

    bool Upload(ImFontAtlas& atlas) noexcept override {
        if (!UploadFontTexture(device_.Get(), image_, atlas.TexPixelsAlpha8,
                atlas.TexWidth, atlas.TexHeight)) return false;
        atlas.ClearTexData();
        return true;
    }

    BindResult Bind(EmbeddedState& state, ImFontAtlas& atlas) noexcept override {
        if (!GetState(state).shader_descriptors.Allocate(&image_.cpu, &image_.gpu)) return BindResult::Failed;
        D3D12_SHADER_RESOURCE_VIEW_DESC view{};
        view.Shader4ComponentMapping = D3D12_DEFAULT_SHADER_4_COMPONENT_MAPPING;
        view.Format = DXGI_FORMAT_R8G8B8A8_UNORM;
        view.ViewDimension = D3D12_SRV_DIMENSION_TEXTURE2D;
        view.Texture2D.MipLevels = 1;
        device_->CreateShaderResourceView(image_.texture.Get(), &view, image_.cpu);
        atlas.SetTexID(image_.gpu.ptr);
        return BindResult::Ready;
    }

    bool CanRelease(EmbeddedState& state) noexcept override {
        return CanReleaseFontAtlas(GetState(state), image_);
    }

    void Release(EmbeddedState& state) noexcept override {
        static_cast<void>(GetState(state).shader_descriptors.Free(image_.cpu, image_.gpu));
    }

private:
    Microsoft::WRL::ComPtr<ID3D12Device> device_;
    Texture image_;
};

struct LeaseReference final {
    std::weak_ptr<abc::PluginScope> scope;
    abc::UiResourceHandle handle;
};

struct TextureEntry final {
    std::vector<LeaseReference> leases;
    dx12::Texture dx12;

    [[nodiscard]] ImTextureID Id() const noexcept {
        return static_cast<ImTextureID>(dx12.gpu.ptr);
    }

    std::uint64_t byte_size{};
    std::uint64_t device_generation{};
    std::uint32_t width{};
    std::uint32_t height{};
};

class EmbeddedUiResourceRenderBackend final : public abc::UiResourceRenderBackend {
public:
    explicit EmbeddedUiResourceRenderBackend(EmbeddedState& state) noexcept : state_(state) {}

    ~EmbeddedUiResourceRenderBackend() override {
        CancelReadbacks();
        fonts_.DeviceLost(state_);
        ReleaseTextures(true);
    }

    bool ReadTexture(abc::IPluginUiResourceRegistry& registry,
        const std::shared_ptr<abc::PluginScope>& scope,abc::UiResourceHandle handle,
        std::span<std::uint8_t> destination) noexcept override {
        try {
            const auto resource = registry.ResourceState(scope,handle);
            if (!resource || resource->kind != abc::UiResourceKind::Texture) return false;
            const auto request = std::make_shared<TextureReadbackRequest>(); request->scope = scope; request->handle = handle;
            const auto token = scope->Register(abc::PluginResourceKind::Texture,"texture-readback",[weak = std::weak_ptr(request)] {
                if (const auto value = weak.lock()) value->Cancel();
            });
            if (!token) return false;
            struct Release { std::shared_ptr<abc::PluginScope> scope; std::uint64_t token; ~Release() { scope->Release(token); } } release{scope,token};
            {
                std::scoped_lock lock(readbacks_mutex_);
                if (readbacks_stopped_ || !readbacks_.empty()) return false;
                readbacks_.push_back(request);
                has_pending_readbacks_.store(true, std::memory_order_release);
            }
            std::function<bool(std::span<std::uint8_t>)> consume;
            {
                std::unique_lock lock(request->mutex);
                // Stop freezes sources before draining Worker leases. Render
                // may already be stopped or waiting for the plugin gate then.
                const auto deadline = std::chrono::steady_clock::now()+std::chrono::seconds(5);
                while (!request->prepared && !request->cancelled && !scope->SourcesFrozen() && std::chrono::steady_clock::now() < deadline)
                    request->ready.wait_until(lock,std::min(deadline,std::chrono::steady_clock::now()+std::chrono::milliseconds(10)));
                if (!request->prepared || request->cancelled || scope->SourcesFrozen()) return false;
                consume = std::move(request->consume);
            }
            return consume && consume(destination);
        } catch (...) { return false; }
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
            if (found == textures_.end() || found->second.device_generation != device_generation_) {
                return false;
            }
            const ImTextureID texture_id = found->second.Id();
            if (texture_id == ImTextureID{}) return false;
            TrackLease(found->second.leases, scope, handle);
            found->second.dx12.release_fence =
                (std::max)(found->second.dx12.release_fence, GetState(state_).next_fence_value);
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
            const ImTextureID texture_id = found->second.Id();
            if (texture_id == ImTextureID{}) return false;
            ImDrawList* const draw_list = request.behind ? ImGui::GetBackgroundDrawList()
                : request.on_top                            ? ImGui::GetForegroundDrawList()
                                                            : ImGui::GetWindowDrawList();
            if (draw_list == nullptr) return false;
            TrackLease(found->second.leases, scope, handle);
            found->second.dx12.release_fence =
                (std::max)(found->second.dx12.release_fence, GetState(state_).next_fence_value);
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
                request.x + origin.x, request.y + origin.y, size.x, size.y, request.rotation_degrees,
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
            if (scope == nullptr || !handle || !CanUploadTexture()) {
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
                existing->second.Id() != ImTextureID{}) {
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
                (state->request.format != abc::UiTextureFormat::Rgba8 &&
                 state->request.format != abc::UiTextureFormat::SharedD3D12) ||
                state->request.encoded_bytes.empty()) {
                return;
            }
            const bool shared = state->request.format == abc::UiTextureFormat::SharedD3D12;
            const std::uint64_t byte_size = shared ?
                static_cast<std::uint64_t>(state->request.width)*state->request.height*4U :
                state->request.encoded_bytes.size();
            std::uint64_t maximum_upload_bytes{};
            // D3D11 hands the pixels directly to the device, without a staging allocation.
            if (!shared && (state->request.width == 0 || state->request.height == 0 ||
                    (!ImmediateMode() && !dx12::EstimateUploadBytes(state->request, maximum_upload_bytes)))) {
                static_cast<void>(registry.MarkTextureFailed(scope, handle));
                return;
            }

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
                maximum_upload_bytes > kUiTextureCacheBudgetBytes - byte_size ||
                resident_texture_bytes_ >
                    kUiTextureCacheBudgetBytes - byte_size - maximum_upload_bytes) {
                MarkTextureFailedForLeases(registry, resource_id, entry);
                textures_.erase(entry_iterator);
                return;
            }

            entry.device_generation = generation;
            entry.width = state->request.width;
            entry.height = state->request.height;
            if (!CreateTexture(entry, state->request, maximum_upload_bytes)) {
                ReleaseTexture(entry);
                MarkTextureFailedForLeases(registry, resource_id, entry);
                textures_.erase(entry_iterator);
                return;
            }
            entry.byte_size = byte_size;
            resident_texture_bytes_ += byte_size + entry.dx12.upload_byte_size;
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
            if (has_pending_readbacks_.load(std::memory_order_acquire) ||
                !active_readbacks_.empty()) {
                ProcessReadbacks(registry);
            }
            if (pending_upload_count_ != 0) {
                ReclaimCompletedUploads();
            }
            const std::uint64_t resource_gen = registry.ResourceMutationGeneration();
            if (resource_gen == 0 || resource_gen != last_gc_resource_generation_) {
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
                if (registry.ResourceMutationGeneration() == resource_gen) {
                    last_gc_resource_generation_ = resource_gen;
                }
            }
            if (!retired_textures_.empty()) {
                ReclaimRetiredTextures();
            }
        } catch (...) {
        }
    }

    void OnDeviceLost() noexcept override {
        try {
            CancelReadbacks();
            pushed_fonts_ = 0;
            device_generation_ = 0;
            last_gc_resource_generation_ = 0;
            fonts_.DeviceLost(state_);
            ReleaseTextures(true);
        } catch (...) {
        }
    }

    bool OnDeviceRebuilt(const std::uint64_t device_generation) noexcept override {
        if (device_generation == 0 || !CanTouchImGui()) return false;
        { std::scoped_lock lock(readbacks_mutex_); readbacks_stopped_ = false; }
        device_generation_ = device_generation;
        last_gc_resource_generation_ = 0;
        // A new backend already has the host fonts configured. OnDeviceLost
        // marks an existing atlas dirty when its device actually changes.
        return true;
    }

private:
    void CancelReadbacks() noexcept {
        std::vector<std::shared_ptr<TextureReadbackRequest>> pending;
        {
            std::scoped_lock lock(readbacks_mutex_);
            readbacks_stopped_ = true;
            pending.swap(readbacks_);
            has_pending_readbacks_.store(false, std::memory_order_release);
        }
        for (const auto& request : pending) request->Cancel();
    }
    void ProcessReadbacks(abc::IPluginUiResourceRegistry& registry) {
        std::erase_if(active_readbacks_,[](const auto& value) { return value->Finished(); });
        std::vector<std::shared_ptr<TextureReadbackRequest>> pending;
        {
            std::scoped_lock lock(readbacks_mutex_);
            pending.swap(readbacks_);
            has_pending_readbacks_.store(false, std::memory_order_release);
        }
        for (const auto& request : pending) {
            if (request->Cancelled() || request->scope->SourcesFrozen() || ImmediateMode() || !GetState(state_).device || !GetState(state_).render_queue) { request->Publish(); continue; }
            PrepareTexture(registry,request->scope,request->handle);
            const auto resource = registry.ResourceState(request->scope,request->handle);
            const auto found = resource ? textures_.find(resource->resource_id) : textures_.end();
            if (found == textures_.end() || !found->second.dx12.texture || active_readbacks_.size() >= 2) { request->Publish(); continue; }
            // Raw UI uploads are recorded into the host frame list. Their copy
            // must finish before this separate readback submission can sample it.
            if (found->second.dx12.upload_fence && GetState(state_).fence && GetState(state_).fence->GetCompletedValue() < found->second.dx12.upload_fence) {
                std::scoped_lock lock(readbacks_mutex_);
                readbacks_.push_back(request);
                has_pending_readbacks_.store(true, std::memory_order_release);
                continue;
            }
            const auto gpu = std::make_shared<TextureReadbackGpu>();
            const bool submitted = gpu->Submit(GetState(state_).device,GetState(state_).render_queue,found->second.dx12.texture.Get(),found->second.dx12.read_state);
            if (gpu->submitted) active_readbacks_.push_back(gpu);
            if (gpu->unfenced) GetState(state_).submission_unfenced = true;
            if (!submitted) { request->Publish(); continue; }
            request->Publish([gpu,weak = std::weak_ptr(request)](std::span<std::uint8_t> destination) {
                const auto owner = weak.lock(); return owner && gpu->Read(destination,*owner);
            });
        }
    }
    // True while the overlay draws through the immediate context, which is the
    // whole of D3D11 submission: no queue, no fences, no descriptor heaps, and
    // therefore none of the deferral the D3D12 paths below need.
    [[nodiscard]] bool ImmediateMode() const noexcept {
        return false;
    }

    [[nodiscard]] bool CanTouchImGui() const noexcept {
        if (state_.imgui_context == nullptr ||
            ImGui::GetCurrentContext() != state_.imgui_context) {
            return false;
        }
        return GetState(state_).initialized && GetState(state_).device != nullptr &&
            GetState(state_).shader_heap != nullptr;
    }

    [[nodiscard]] bool CanUploadTexture() const noexcept {
        if (!CanTouchImGui()) return false;
        if (ImmediateMode()) return true;
        return GetState(state_).command_list != nullptr && GetState(state_).shader_descriptors.Available() != 0;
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
        TextureEntry& entry, const abc::UiTextureRequest& request,
        const std::uint64_t maximum_upload_bytes) noexcept {
        if (request.format != abc::UiTextureFormat::SharedD3D12) {
            if (request.width == 0 || request.height == 0 || request.encoded_bytes.empty() ||
                static_cast<std::uint64_t>(request.width) * request.height * 4U !=
                    request.encoded_bytes.size()) {
                return false;
            }
        }
        return dx12::CreateTexture(GetState(state_), entry.dx12, request, maximum_upload_bytes,
            pending_upload_count_);
    }

    void CommitFontAtlas(abc::IPluginUiResourceRegistry& registry) noexcept override {
        if (!fonts_.Pending() || !device_generation_ || !CanTouchImGui()) return;
        fonts_.Commit(state_, registry, device_generation_, [this] {
            return std::make_unique<FontTexture>(GetState(state_).device);
        });
    }

    [[nodiscard]] bool IsFenceComplete(const TextureEntry& entry) const noexcept {
        if (ImmediateMode()) return true;
        return entry.dx12.release_fence == 0 ||
            (GetState(state_).fence != nullptr && GetState(state_).fence->GetCompletedValue() >=
                (std::max)(entry.dx12.release_fence, GetState(state_).last_ui_replay_fence));
    }

    [[nodiscard]] bool IsUploadFenceComplete(const TextureEntry& entry) const noexcept {
        if (ImmediateMode()) return true;
        return entry.dx12.upload_fence == 0 ||
            (GetState(state_).fence != nullptr && GetState(state_).fence->GetCompletedValue() >= entry.dx12.upload_fence);
    }

    void ReleaseResidentBytes(const std::uint64_t byte_size) noexcept {
        if (resident_texture_bytes_ >= byte_size) resident_texture_bytes_ -= byte_size;
        else resident_texture_bytes_ = 0;
    }

    void ReleaseUpload(TextureEntry& entry) noexcept {
        if (entry.dx12.upload != nullptr) {
            entry.dx12.upload.Reset();
            if (pending_upload_count_ != 0) --pending_upload_count_;
        }
        ReleaseResidentBytes(entry.dx12.upload_byte_size);
        entry.dx12.upload_byte_size = 0;
        entry.dx12.upload_fence = 0;
    }

    void ReclaimCompletedUploads() noexcept {
        const auto reclaim = [this](TextureEntry& entry) {
            if (entry.dx12.upload != nullptr && IsUploadFenceComplete(entry)) ReleaseUpload(entry);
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
            if (iterator->dx12.upload != nullptr && IsUploadFenceComplete(*iterator)) {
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
        if (entry.dx12.cpu.ptr != 0 || entry.dx12.gpu.ptr != 0) {
            static_cast<void>(GetState(state_).shader_descriptors.Free(entry.dx12.cpu, entry.dx12.gpu));
            entry.dx12.cpu = {};
            entry.dx12.gpu = {};
        }
        ReleaseUpload(entry);
        entry.dx12.texture.Reset();
        ReleaseResidentBytes(entry.byte_size);
        entry.byte_size = 0;
        entry.dx12.release_fence = 0;
    }

    EmbeddedState& state_;
    std::mutex readbacks_mutex_;
    std::vector<std::shared_ptr<TextureReadbackRequest>> readbacks_;
    std::atomic_bool has_pending_readbacks_{};
    std::vector<std::shared_ptr<TextureReadbackGpu>> active_readbacks_;
    bool readbacks_stopped_{};
    std::unordered_map<std::uint64_t, TextureEntry> textures_;
    std::vector<TextureEntry> retired_textures_;
    EmbeddedFonts fonts_;
    std::uint64_t resident_texture_bytes_{};
    std::uint64_t device_generation_{};
    std::uint64_t last_gc_resource_generation_{};
    std::size_t pending_upload_count_{};
    std::size_t pushed_fonts_{};
};

}  // namespace

std::shared_ptr<abc::UiResourceRenderBackend>
CreateEmbeddedUiResourceRenderBackend(EmbeddedState& state) noexcept {
    try {
        return std::make_shared<EmbeddedUiResourceRenderBackend>(state);
    } catch (...) {
        return {};
    }
}

}  // namespace render::dx12

ABC_NAMESPACE_END
