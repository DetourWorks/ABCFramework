#pragma once

#include <abc/brand_config.hpp>

#include "abc/structured_logger.hpp"


#include "abc/plugin_catalog.hpp"

#include <atomic>
#include <cstdint>
#include <filesystem>
#include <memory>
#include <optional>
#include <stop_token>
#include <string>
#include <system_error>

ABC_NAMESPACE_BEGIN



// Reserve a fresh PID directory; use a short numeric suffix on collision.
std::filesystem::path CreatePluginCacheDirectory(const std::filesystem::path& plugin_directory);

// Cache files use normal Win32 delete-on-close semantics. POSIX unlink and
// unconditional FILE_WRITE_ATTRIBUTES access are not needed for private caches.
bool RemovePluginCacheTree(const std::filesystem::path& path, std::error_code& error,
    std::stop_token stop = {}, const std::shared_ptr<StructuredLogger>& logger = {}) noexcept;

struct PluginCacheReclaimResult {
    std::size_t reclaimed{};
    std::size_t in_use{};
    std::size_t failed{};
};

// Worker maintenance; owner leases retain active and quarantined generations.
PluginCacheReclaimResult ReclaimStalePluginCaches(const std::filesystem::path& cache_root,
    std::stop_token stop, const std::shared_ptr<StructuredLogger>& logger) noexcept;

struct PluginShadowGeneration {
    std::string plugin_id;
    std::uint64_t generation{};
    std::filesystem::path package_root;
    std::filesystem::path entry_file;
    PluginManifest manifest;
    std::string manifest_bytes;
};

struct PluginShadowResult {
    std::optional<PluginShadowGeneration> shadow;
    std::string error;

    [[nodiscard]] bool Ok() const noexcept { return shadow.has_value(); }
};

struct PluginShadowStoreOptions {
    bool atomic_publish{true};
};

class PluginShadowStore final {
public:
    explicit PluginShadowStore(std::filesystem::path root, PluginShadowStoreOptions options = {});

    [[nodiscard]] PluginShadowResult Stage(const PluginCatalogEntry& entry);
    void Retire(const PluginShadowGeneration& generation) noexcept;
    void CleanupPluginExcept(
        std::string_view plugin_id, std::optional<std::uint64_t> keep_generation) noexcept;
    void Cleanup() noexcept;

    [[nodiscard]] const std::filesystem::path& Root() const noexcept { return root_; }

private:
    void RemoveTree(const std::filesystem::path& path, std::error_code& error) const noexcept;
    std::filesystem::path root_;
    PluginShadowStoreOptions options_;
    std::atomic<std::uint64_t> next_generation_{1};
};

ABC_NAMESPACE_END
