#include <abc/plugin_module_loader.hpp>
#include <abc/plugin_image_quiesce.hpp>

#include <Psapi.h>
#include <utility>

ABC_NAMESPACE_BEGIN
namespace {

class Win32PluginModule final : public IPluginModule {
public:
    ~Win32PluginModule() override {
        // On timeout the OS reference stays owned by the process. It must never
        // be freed while a rejected or quarantined plugin still executes.
        static_cast<void>(Unload(std::chrono::steady_clock::now() + std::chrono::seconds(5)));
    }

    bool Load(const std::filesystem::path& entry_path, DWORD& error) {
        const auto binary = std::filesystem::absolute(entry_path);
        struct SearchDirectory final {
            DLL_DIRECTORY_COOKIE cookie{};
            ~SearchDirectory() { if (cookie) RemoveDllDirectory(cookie); }
        } search{AddDllDirectory(binary.parent_path().c_str())};
        module_ = LoadLibraryExW(binary.c_str(), nullptr,
            LOAD_LIBRARY_SEARCH_DLL_LOAD_DIR | LOAD_LIBRARY_SEARCH_USER_DIRS |
            LOAD_LIBRARY_SEARCH_DEFAULT_DIRS);
        if (!module_) {
            error = GetLastError();
            return false;
        }
        MODULEINFO info{};
        if (K32GetModuleInformation(GetCurrentProcess(), module_, &info, sizeof(info))) {
            size_ = info.SizeOfImage;
        }
        error = ERROR_SUCCESS;
        return true;
    }

    void* ExportAddress(std::string_view name) const noexcept override {
        if (!module_ || name.empty() || name.find('\0') != std::string_view::npos) return nullptr;
        try {
            const std::string terminated(name);
            return reinterpret_cast<void*>(GetProcAddress(module_, terminated.c_str()));
        } catch (...) { return nullptr; }
    }
    std::uintptr_t BaseAddress() const noexcept override {
        return reinterpret_cast<std::uintptr_t>(module_);
    }
    std::size_t ImageSize() const noexcept override { return size_; }
    bool QuiesceThreads(std::chrono::steady_clock::time_point deadline) const noexcept override {
        if (!module_) return true;
        // An unknown range cannot be proven drained. Retain it rather than
        // releasing a module whose callbacks may still be live.
        return size_ != 0 && QuiescePluginImageThreads(BaseAddress(), size_, deadline);
    }
    bool Unload(std::chrono::steady_clock::time_point deadline) noexcept override {
        if (!module_) return true;
        if (!QuiesceThreads(deadline)) return false;
        try {
            if (!FreeLibrary(module_)) return false;
            module_ = nullptr;
            size_ = 0;
            return true;
        } catch (...) { return false; }
    }

private:
    HMODULE module_{};
    std::size_t size_{};
};

void SetLoadError(PluginModuleLoadResult& result, DWORD error, std::string_view message) noexcept {
    result.win32_error = error;
    try { result.error.assign(message); } catch (...) {}
}

}

PluginModuleLoadResult Win32LoadLibraryPluginModuleLoader::Load(
    const std::filesystem::path& entry_path) noexcept {
    PluginModuleLoadResult result;
    if (entry_path.empty()) {
        SetLoadError(result, ERROR_INVALID_PARAMETER, "plugin image path is empty");
        return result;
    }
    try {
        // Allocate ownership before LoadLibrary can run any plugin code.
        auto module = std::make_unique<Win32PluginModule>();
        DWORD error{};
        if (!module->Load(entry_path, error)) {
            SetLoadError(result, error, "plugin library could not be loaded");
            return result;
        }
        result.module = std::move(module);
    } catch (const std::exception& error) {
        SetLoadError(result, ERROR_DLL_INIT_FAILED, error.what());
    } catch (...) {
        SetLoadError(result, ERROR_DLL_INIT_FAILED, "plugin library loading raised an exception");
    }
    return result;
}

ABC_NAMESPACE_END
