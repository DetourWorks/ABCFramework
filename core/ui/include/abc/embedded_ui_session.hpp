#pragma once

#include <abc/platform_host.hpp>

ABC_NAMESPACE_BEGIN

// One instance per embedded run. Replacing the device does not start a new
// session. A quarantined UI may retain its own confirmation until it drains.
class EmbeddedUiSession final {
  public:
    [[nodiscard]] bool Prepare(PluginManager& plugins, PlatformDiagnostics diagnostics,
        const std::shared_ptr<PluginManager>& owner);

  private:
    std::shared_ptr<bool> notice_accepted_;
};

ABC_NAMESPACE_END
