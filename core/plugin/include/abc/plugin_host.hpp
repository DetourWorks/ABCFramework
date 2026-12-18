#pragma once

#include <abc/brand_config.hpp>
#include <abc/plugin_module_loader.hpp>

#include "abc/plugin_compatibility.hpp"
#include "abc/plugin_scope.hpp"
#include <abc/brand_abi_aliases.hpp>

#include <chrono>
#include <filesystem>
#include <memory>
#include <string>
#include <string_view>
#include <vector>

ABC_NAMESPACE_BEGIN

enum class PluginState {
    Discovered,
    Loaded,
    Started,
    Stopping,
    Stopped,
    Failed,
};

const char* PluginStateName(PluginState state) noexcept;

struct PluginRecord {
    std::string id;
    std::string name;
    std::string version;
    std::string author;
    std::filesystem::path path;
    std::uint64_t generation{};
    PluginState state{PluginState::Discovered};
    std::string last_error;
};

struct PluginStopReport {
    bool stopped{};
    bool drained{};
    std::size_t revoked{};
    std::size_t in_flight_at_timeout{};
};

/* Owns every loaded plugin.  One host per process; the ledger is shared with the rest
 * of the runtime so there is a single answer to "what is still alive?".
 */
class PluginHost {
public:
    explicit PluginHost(std::shared_ptr<IPluginModuleLoader> module_loader = {},
                        PluginLoadPolicy load_policy = {});
    virtual ~PluginHost();

    PluginHost(const PluginHost&) = delete;
    PluginHost& operator=(const PluginHost&) = delete;

    /* Supplies the API table handed to every plugin.  Must be called before Load.
     * The allocator inside it is what plugins use for cross-boundary allocations. */
    void SetHostApi(const abi::HostApiV1& api);
    [[nodiscard]] const abi::HostApiV1& HostApi() const noexcept { return api_; }

    /* Load the module, resolve the branded V1 entry, validate the ABI, then on_load.
     * Returns the plugin id, or an empty string on failure (see LastError()). */
    [[nodiscard]] std::string Load(const std::filesystem::path& dll_path);

    bool Start(std::string_view id);
    /* Freezes callbacks, drains with `deadline`, revokes resources, calls on_stop,
     * then revokes anything the plugin registered during on_stop. */
    PluginStopReport Stop(
        std::string_view id,
        std::chrono::milliseconds deadline = std::chrono::seconds(5));
    /* Stop (if needed) and FreeLibrary.  Refuses -- returning false -- while callbacks
     * are still in flight, because unloading then would be a use-after-free. */
    bool Unload(
        std::string_view id,
        std::chrono::milliseconds deadline = std::chrono::seconds(5));

    /* Broadcast to the Game domain.  A plugin that is not Started is skipped. */
    void Update(double delta_seconds);
    /* Broadcast to the Render domain, inside Present. */
    void Draw(const abi::UiServiceV1* ui);

    [[nodiscard]] std::vector<PluginRecord> Plugins() const;
    [[nodiscard]] const PluginRecord* Find(std::string_view id) const;
    [[nodiscard]] const std::string& LastError() const noexcept { return last_error_; }
    [[nodiscard]] std::shared_ptr<ResourceLedger> Ledger() const noexcept { return ledger_; }

private:
    struct Loaded;
    [[nodiscard]] Loaded* Get(std::string_view id);
    [[nodiscard]] const Loaded* Get(std::string_view id) const;

    std::shared_ptr<ResourceLedger> ledger_;
    std::shared_ptr<IPluginModuleLoader> module_loader_;
    PluginLoadPolicy load_policy_;
    abi::HostApiV1 api_{};
    std::vector<std::unique_ptr<Loaded>> plugins_;
    std::string last_error_;
    std::uint64_t next_generation_{1};
};

ABC_NAMESPACE_END
