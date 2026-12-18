#pragma once

#include <abc/platform_host_page_provider.hpp>
#include <abc/ue5/compatibility.hpp>

#include <optional>
#include <vector>

ABC_NAMESPACE_BEGIN
namespace ue5 {

struct CompatibilityPageLabels {
    MessageId title{};
    MessageId developer_title{};
    std::array<MessageId, 4> levels{};
};

struct CompatibilityPageOptions {
    CompatibilityPageLabels labels;
    std::vector<std::string> required_features;
    std::string missing_provider_reason;
    std::string features_table_id;
    std::string build_table_id;
    std::string columns_table_id;
    std::function<EngineCompatibilitySnapshot()> compatibility;
    std::function<void(PluginManager&)> host_services_published;
    std::function<void(PluginManager&)> host_services_revoked;
};

[[nodiscard]] std::shared_ptr<IPlatformHostPageProvider> CreateUe5PlatformHostPageProvider(
    CompatibilityPageOptions);

} // namespace ue5
ABC_NAMESPACE_END
