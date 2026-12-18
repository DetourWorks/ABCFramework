#include <abc/plugin_module_loader.hpp>
#include <abc/plugin_manual_map.hpp>

#include <utility>

ABC_NAMESPACE_BEGIN
namespace {

class ManualMapPluginModule final : public IPluginModule {
public:
    explicit ManualMapPluginModule(std::unique_ptr<MappedPluginImage> image) noexcept
        : image_(std::move(image)) {}
    void* ExportAddress(std::string_view name) const noexcept override {
        return image_ ? image_->ExportAddress(name) : nullptr;
    }
    std::uintptr_t BaseAddress() const noexcept override {
        return image_ ? image_->BaseAddress() : 0;
    }
    std::size_t ImageSize() const noexcept override {
        return image_ ? image_->ImageSize() : 0;
    }
    bool QuiesceThreads(std::chrono::steady_clock::time_point deadline) const noexcept override {
        return !image_ || image_->QuiesceThreads(deadline);
    }
    bool Unload(std::chrono::steady_clock::time_point deadline) noexcept override {
        if (!image_) return true;
        if (!image_->Unload(deadline)) return false;
        image_.reset();
        return true;
    }
private:
    std::unique_ptr<MappedPluginImage> image_;
};

}

PluginModuleLoadResult ManualMapPluginModuleLoader::Load(
    const std::filesystem::path& entry_path) noexcept {
    PluginModuleLoadResult result;
    try {
        auto mapped = MappedPluginImage::Load(entry_path, compatibility_mode_);
        if (!mapped.Ok()) {
            result.error = std::move(mapped.error);
            result.win32_error = ERROR_BAD_EXE_FORMAT;
            return result;
        }
        result.module = std::make_unique<ManualMapPluginModule>(std::move(mapped.image));
    } catch (const std::exception& error) {
        result.win32_error = ERROR_DLL_INIT_FAILED;
        try { result.error = error.what(); } catch (...) {}
    } catch (...) {
        result.win32_error = ERROR_DLL_INIT_FAILED;
        try { result.error = "plugin manual mapping raised an exception"; } catch (...) {}
    }
    return result;
}

ABC_NAMESPACE_END
