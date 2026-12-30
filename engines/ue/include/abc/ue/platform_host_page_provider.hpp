#pragma once

#include <abc/platform_host_page_provider.hpp>
#include <abc/ue/compatibility.hpp>
#include <abc/ue/profile_runtime.hpp>

#include <array>
#include <functional>
#include <memory>
#include <string>
#include <vector>

ABC_NAMESPACE_BEGIN
namespace ue {

struct CompatibilityPageLabels {
    MessageId title{};
    MessageId developer_title{};
    std::array<MessageId, 4> levels{};
    // Optional literal overrides when a host does not define dedicated route MessageIds.
    std::string title_override;
    std::string developer_title_override;
};

struct CompatibilityPageOptions {
    CompatibilityPageLabels labels;
    std::vector<std::string> required_features;
    std::string missing_provider_reason;
    std::string features_table_id{"PlatformUeFeatures"};
    std::string build_table_id{"PlatformUeBuild"};
    std::string columns_table_id{"PlatformDeveloperUeColumns"};
    std::function<EngineCompatibilitySnapshot()> compatibility;
    std::function<void(PluginManager&)> host_services_published;
    std::function<void(PluginManager&)> host_services_revoked;
};

[[nodiscard]] std::shared_ptr<IPlatformHostPageProvider> CreateUePlatformHostPageProvider(
    CompatibilityPageOptions options);

[[nodiscard]] std::shared_ptr<IPlatformHostPageProvider> CreateUeRuntimePageProvider(
    std::shared_ptr<UeProfileRuntime> profile_runtime,
    CompatibilityPageOptions options = {});

}  // namespace ue
ABC_NAMESPACE_END
