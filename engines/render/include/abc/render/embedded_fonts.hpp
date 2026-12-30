#pragma once

#include <abc/plugin_ui_contracts.hpp>

#include <memory>
#include <unordered_map>
#include <vector>

struct ImFont;
struct ImFontAtlas;

ABC_NAMESPACE_BEGIN
namespace render {
struct EmbeddedState;
struct FontRaster;

// Upload only touches this job's texture and the captured device. Binding
// and descriptor retirement belong to the renderer after its frame fence.
class EmbeddedFontTexture {
public:
    virtual ~EmbeddedFontTexture() = default;
    [[nodiscard]] virtual bool Upload(ImFontAtlas&) noexcept = 0;
    // A device restricted to its owner thread can finish a large upload over
    // multiple frames. Keep the current atlas drawable until the last row.
    enum class BindResult { Pending, Ready, Failed };
    [[nodiscard]] virtual BindResult Bind(EmbeddedState&, ImFontAtlas&) noexcept = 0;
    // Called on the owner after the raster worker finishes, including on
    // cancellation. The resource itself remains owned by this texture.
    virtual void FinishUpload(EmbeddedState&) noexcept {}
    [[nodiscard]] virtual bool CanRelease(EmbeddedState&) noexcept { return true; }
    virtual void Release(EmbeddedState&) noexcept {}
};

// One logical set per renderer. The registry owns handles and staging charges;
// this set only refers to immutable input and the currently drawable faces.
class EmbeddedFonts final {
public:
    void Prepare(IPluginUiResourceRegistry&, const std::shared_ptr<PluginScope>&,
        UiResourceHandle, std::uint64_t device_generation) noexcept;
    // Collect after Prepare so a newly acquired lease can take over a resident face.
    void RequestCollection() noexcept { collect_ = !faces_.empty(); }
    void DeviceLost(EmbeddedState&) noexcept;
    [[nodiscard]] ImFont* Find(std::uint64_t resource_id) const noexcept;
    [[nodiscard]] bool Pending() const noexcept { return collect_ || dirty_ || raster_ || retired_; }
    using TextureFactory = std::function<std::unique_ptr<EmbeddedFontTexture>()>;
    void Commit(EmbeddedState&, IPluginUiResourceRegistry&,
        std::uint64_t device_generation, const TextureFactory& create) noexcept;

private:
    struct Lease {
        std::weak_ptr<PluginScope> scope;
        UiResourceHandle handle;
    };
    struct Face {
        std::vector<Lease> leases;
        std::shared_ptr<const std::vector<std::uint8_t>> bytes;
        float pixels{};
        UiGlyphRange range{};
        ImFont* font{};
    };
    void Collect(IPluginUiResourceRegistry&);
    void Publish(IPluginUiResourceRegistry&, std::uint64_t device_generation, bool success);
    void Select(EmbeddedState&, std::shared_ptr<ImFontAtlas>,
        std::unique_ptr<EmbeddedFontTexture>) noexcept;
    void Reclaim(EmbeddedState&, bool force) noexcept;
    void Discard(EmbeddedState&) noexcept;
    std::unordered_map<std::uint64_t, Face> faces_;
    std::shared_ptr<ImFontAtlas> host_;
    std::unique_ptr<EmbeddedFontTexture> active_;
    std::unique_ptr<EmbeddedFontTexture> retired_;
    std::shared_ptr<ImFontAtlas> retired_atlas_;
    std::shared_ptr<FontRaster> raster_;
    bool collect_{};
    bool dirty_{};
};

}  // namespace render
ABC_NAMESPACE_END
