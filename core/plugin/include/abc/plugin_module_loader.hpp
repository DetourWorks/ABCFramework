#pragma once

#include <abc/brand_config.hpp>
#include <Windows.h>

#include <chrono>
#include <cstddef>
#include <cstdint>
#include <filesystem>
#include <memory>
#include <string>
#include <string_view>

ABC_NAMESPACE_BEGIN

class IPluginModule {
public:
    virtual ~IPluginModule() = default;
    [[nodiscard]] virtual void* ExportAddress(std::string_view name) const noexcept = 0;
    [[nodiscard]] virtual std::uintptr_t BaseAddress() const noexcept = 0;
    [[nodiscard]] virtual std::size_t ImageSize() const noexcept = 0;
    [[nodiscard]] virtual bool QuiesceThreads(
        std::chrono::steady_clock::time_point deadline) const noexcept = 0;
    // A failed drain retains the image and its callable exports. The host keeps
    // the module, generation context and package quarantined until process exit.
    [[nodiscard]] virtual bool Unload(std::chrono::steady_clock::time_point deadline =
        std::chrono::steady_clock::now() + std::chrono::seconds(5)) noexcept = 0;
};

struct PluginModuleLoadResult final {
    std::unique_ptr<IPluginModule> module;
    std::string error;
    DWORD win32_error{ERROR_SUCCESS};
    [[nodiscard]] bool Ok() const noexcept { return module != nullptr; }
};

class IPluginModuleLoader {
public:
    virtual ~IPluginModuleLoader() = default;
    [[nodiscard]] virtual PluginModuleLoadResult Load(
        const std::filesystem::path& entry_path) noexcept = 0;
    [[nodiscard]] virtual std::string_view Name() const noexcept = 0;
};

class Win32LoadLibraryPluginModuleLoader final : public IPluginModuleLoader {
public:
    [[nodiscard]] PluginModuleLoadResult Load(const std::filesystem::path& entry_path) noexcept override;
    [[nodiscard]] std::string_view Name() const noexcept override { return "Win32"; }
};

class ManualMapPluginModuleLoader final : public IPluginModuleLoader {
public:
    explicit ManualMapPluginModuleLoader(bool compatibility_mode = false) noexcept
        : compatibility_mode_(compatibility_mode) {}
    // Configure on the owning Lifecycle thread before loading generations.
    void SetCompatibilityMode(bool value) noexcept { compatibility_mode_ = value; }
    [[nodiscard]] PluginModuleLoadResult Load(const std::filesystem::path& entry_path) noexcept override;
    [[nodiscard]] std::string_view Name() const noexcept override { return "ManualMap"; }
private:
    bool compatibility_mode_{};
};

ABC_NAMESPACE_END
