#pragma once
#include <abc/brand_config.hpp>
#include <abc/ui_config.hpp>
#include <abc/plugin_ui_contracts.hpp>
#include "abc/plugin_scope.hpp"
ABC_NAMESPACE_BEGIN

struct UiResourceRegistryOptions final {
    bool allow_shared_gpu_textures{ABC_UI_ALLOW_SHARED_GPU_TEXTURES != 0};
};

class UiResourceRegistry final : public abc::IPluginUiResourceRegistry {
public:
    explicit UiResourceRegistry(
        std::size_t staging_byte_budget = kDefaultUiResourceStagingByteBudget,
        UiResourceRegistryOptions options = {});
    ~UiResourceRegistry();

    UiResourceRegistry(const UiResourceRegistry&) = delete;
    UiResourceRegistry& operator=(const UiResourceRegistry&) = delete;

    [[nodiscard]] UiResourceHandle RegisterWindow(
        const std::shared_ptr<PluginScope>& scope, UiWindowRequest request);
    [[nodiscard]] bool OpenWindow(
        const std::shared_ptr<PluginScope>& scope, UiResourceHandle handle);
    [[nodiscard]] bool CloseWindow(
        const std::shared_ptr<PluginScope>& scope, UiResourceHandle handle);
    [[nodiscard]] bool ToggleWindow(
        const std::shared_ptr<PluginScope>& scope, UiResourceHandle handle);
    [[nodiscard]] bool ShouldDrawWindow(
        const std::shared_ptr<PluginScope>& scope, UiResourceHandle handle) const;
    [[nodiscard]] bool SetWindowConstraints(
        const std::shared_ptr<PluginScope>& scope, UiResourceHandle handle,
        UiWindowConstraints constraints);
    [[nodiscard]] bool SetWindowSize(
        const std::shared_ptr<PluginScope>& scope, UiResourceHandle handle,
        float width, float height);
    [[nodiscard]] std::optional<UiWindowSnapshot> WindowState(
        const std::shared_ptr<PluginScope>& scope, UiResourceHandle handle) const;

    // Host visibility controls operate on a plugin's complete managed-window
    // group. Opening an entirely closed group restores its default-open windows,
    // or its first registered window when no default exists.
    [[nodiscard]] UiWindowGroupState WindowGroupState(
        const std::shared_ptr<PluginScope>& scope) const noexcept;
    [[nodiscard]] bool SetWindowGroupOpen(
        const std::shared_ptr<PluginScope>& scope, bool open) noexcept;

    // Exported records are sorted by stable ID. Import replaces the persistent
    // store atomically and applies matching records to currently live windows.
    [[nodiscard]] std::vector<UiWindowPersistentState> ExportPersistentWindowState() const;
    [[nodiscard]] bool ImportPersistentWindowState(
        std::vector<UiWindowPersistentState> state);

    // Reserve unbound capacity before copying an ABI byte span into a request.
    // A token is consumed by the matching Request* call or released explicitly.
    [[nodiscard]] UiResourceStagingReservation ReserveStaging(std::size_t byte_count) noexcept;
    [[nodiscard]] bool ReleaseStaging(UiResourceStagingReservation reservation) noexcept;
    // Reserve a prospective replacement payload before a Worker decodes it.
    // The reservation is canonical-resource scoped, so duplicate leases do not
    // multiply the host-wide capacity charge.
    [[nodiscard]] bool ReserveResourceStaging(
        const std::shared_ptr<PluginScope>& scope, UiResourceHandle handle,
        std::size_t byte_count) noexcept;
    [[nodiscard]] std::size_t StagingBytesInUse() const noexcept;
    [[nodiscard]] std::size_t StagingByteBudget() const noexcept;

    [[nodiscard]] UiResourceHandle RequestFont(
        const std::shared_ptr<PluginScope>& scope, UiFontRequest request,
        UiResourceStagingReservation reservation = {});
    [[nodiscard]] UiResourceHandle RequestTexture(
        const std::shared_ptr<PluginScope>& scope, UiTextureRequest request,
        UiResourceStagingReservation reservation = {});
    [[nodiscard]] UiResourceHandle RequestPreparedTexture(
        const std::shared_ptr<PluginScope>& scope, PreparedUiTexture texture);
    [[nodiscard]] std::optional<UiFontSnapshot> FontState(
        const std::shared_ptr<PluginScope>& scope, UiResourceHandle handle) const;
    [[nodiscard]] std::optional<UiTextureSnapshot> TextureState(
        const std::shared_ptr<PluginScope>& scope, UiResourceHandle handle) const;
    // These return the logical request for a live lease. They are intended for
    // a worker/render bridge and do not expose backend objects.
    [[nodiscard]] std::optional<UiFontRequest> FontRequest(
        const std::shared_ptr<PluginScope>& scope, UiResourceHandle handle) const;
    [[nodiscard]] std::optional<UiTextureRequest> TextureRequest(
        const std::shared_ptr<PluginScope>& scope, UiResourceHandle handle) const;
    // Worker staging updates replace only the data payload. A failed or
    // revoked resource cannot be revived by a stale worker completion.
    [[nodiscard]] bool SetFontData(
        const std::shared_ptr<PluginScope>& scope, UiResourceHandle handle,
        std::vector<std::uint8_t> encoded_bytes) noexcept;
    [[nodiscard]] bool SetTextureData(
        const std::shared_ptr<PluginScope>& scope, UiResourceHandle handle,
        std::vector<std::uint8_t> encoded_bytes, UiTextureFormat format,
        std::uint32_t width, std::uint32_t height) noexcept;
    [[nodiscard]] std::optional<UiResourceSnapshot> ResourceState(
        const std::shared_ptr<PluginScope>& scope, UiResourceHandle handle) const;
    [[nodiscard]] std::vector<UiResourceSnapshot> Resources(
        const std::shared_ptr<PluginScope>& scope) const;
    // Host diagnostics use this to verify that scope revocation left no live
    // Window/Font/Texture leases behind after a plugin generation stops.
    [[nodiscard]] std::size_t ResourceLeaseCount() const noexcept;

    // Host-only backend coordination. A cache entry can outlive an individual
    // lease while another duplicate lease has not reached Prepare* yet.
    [[nodiscard]] bool IsResourceLive(std::uint64_t resource_id) const noexcept;

    // These transitions are host-only coordination points for decode/upload
    // workers. They still require the owning scope, which rejects stale leases.
    [[nodiscard]] bool MarkFontFailed(
        const std::shared_ptr<PluginScope>& scope, UiResourceHandle handle) noexcept;
    [[nodiscard]] bool MarkTextureFailed(
        const std::shared_ptr<PluginScope>& scope, UiResourceHandle handle) noexcept;
    [[nodiscard]] bool MarkFontReady(
        const std::shared_ptr<PluginScope>& scope, UiResourceHandle handle,
        std::uint64_t device_generation) noexcept;
    [[nodiscard]] bool MarkTextureReady(
        const std::shared_ptr<PluginScope>& scope, UiResourceHandle handle,
        std::uint64_t device_generation, std::uint32_t width, std::uint32_t height) noexcept;
    [[nodiscard]] bool RetryFont(
        const std::shared_ptr<PluginScope>& scope, UiResourceHandle handle) noexcept;
    [[nodiscard]] bool RetryTexture(
        const std::shared_ptr<PluginScope>& scope, UiResourceHandle handle) noexcept;

    // Render-host only. This applies the current host DPI multiplier without
    // changing a plugin request's canonical identity. Ready fonts return to
    // Queued so the backend rebuilds the atlas at the new effective size.
    [[nodiscard]] bool SetHostFontScale(float scale) noexcept;

    // Initial device generation is one. Invalidate returns a new generation
    // and marks ready resources stale. Rebuild only acknowledges the current
    // generation; individual resources become Ready only after their backend
    // upload or atlas build calls Mark*Ready.
    [[nodiscard]] std::uint64_t DeviceGeneration() const noexcept;
    [[nodiscard]] std::uint64_t InvalidateDeviceResources() noexcept;
    [[nodiscard]] bool RebuildDeviceResources(std::uint64_t generation) noexcept;

    // Monotonic lock-free mutation counters for render-thread fast paths.
    [[nodiscard]] std::uint64_t ResourceMutationGeneration() const noexcept;
    [[nodiscard]] std::uint64_t WindowVisibilityGeneration() const noexcept;

    // Releases one resource lease. Scope teardown instead calls the ledger
    // revoker registered at creation time, which reaches the same path.
    [[nodiscard]] bool Release(
        const std::shared_ptr<PluginScope>& scope, UiResourceHandle handle) noexcept;

private:
    class Impl;
    std::shared_ptr<Impl> impl_;
};

ABC_NAMESPACE_END
