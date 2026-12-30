#include <abc/ue/platform_host_page_provider.hpp>

#include <imgui.h>

#include <algorithm>
#include <array>
#include <utility>

ABC_NAMESPACE_BEGIN
namespace ue {
namespace {

ImVec4 Color(const std::array<float, 4>& color) noexcept {
    return {color[0], color[1], color[2], color[3]};
}

const char* SafeText(const PlatformHostPageContext& context, MessageId id,
                     const char* fallback) noexcept {
    if (id != MessageId{} && context.text != nullptr) {
        const char* value = context.text(id);
        if (value != nullptr && value[0] != '\0') return value;
    }
    return fallback;
}

const char* CompatibilityLevelName(
    const PlatformHostPageContext& context,
    CompatibilityLevel level,
    const CompatibilityPageOptions& options) noexcept {
    switch (level) {
    case CompatibilityLevel::Unknown:
        return SafeText(context, options.labels.levels[0],
            SafeText(context, MessageId::CommonUnknown, "Unknown"));
    case CompatibilityLevel::CoreOnly:
        return SafeText(context, options.labels.levels[1], "Core only");
    case CompatibilityLevel::Partial:
        return SafeText(context, options.labels.levels[2], "Partial");
    case CompatibilityLevel::Supported:
        return SafeText(context, options.labels.levels[3], "Supported");
    }
    return SafeText(context, MessageId::CommonUnknown, "Unknown");
}

const char* ResolveTitle(
    const PlatformHostPageContext& context,
    const CompatibilityPageOptions& options) noexcept {
    if (!options.labels.title_override.empty()) return options.labels.title_override.c_str();
    return SafeText(context, options.labels.title, "UE Compatibility");
}

const char* ResolveDeveloperTitle(
    const PlatformHostPageContext& context,
    const CompatibilityPageOptions& options) noexcept {
    if (!options.labels.developer_title_override.empty()) {
        return options.labels.developer_title_override.c_str();
    }
    if (options.labels.developer_title != MessageId{}) {
        return SafeText(context, options.labels.developer_title, ResolveTitle(context, options));
    }
    return ResolveTitle(context, options);
}

void DrawFeatureMatrix(
    const PlatformHostPageContext& context, const CompatibilityPageOptions& options) {
    const auto& compatibility = context.compatibility;
    ImGui::TextUnformatted(context.text(MessageId::PluginsFeatureMatrix));
    if (compatibility.features.empty()) {
        ImGui::TextDisabled("%s", context.text(MessageId::PluginsFeatureProviderMissing));
    } else {
        const int columns = context.compact ? 3 : 4;
        const char* table_id = options.features_table_id.empty()
            ? "PlatformUeFeatures" : options.features_table_id.c_str();
        if (ImGui::BeginTable(table_id, columns,
                ImGuiTableFlags_RowBg | ImGuiTableFlags_BordersInnerH |
                ImGuiTableFlags_SizingStretchProp)) {
            ImGui::TableSetupColumn(context.text(MessageId::CommonFeature),
                ImGuiTableColumnFlags_WidthStretch, 1.0f);
            ImGui::TableSetupColumn(context.text(MessageId::CommonAvailability),
                ImGuiTableColumnFlags_WidthFixed, 96.0f);
            ImGui::TableSetupColumn(context.text(MessageId::CommonValidation),
                ImGuiTableColumnFlags_WidthFixed, 88.0f);
            if (!context.compact) {
                ImGui::TableSetupColumn(context.text(MessageId::CommonReason),
                    ImGuiTableColumnFlags_WidthStretch, 1.2f);
            }
            ImGui::TableHeadersRow();
            for (const auto& feature : compatibility.features) {
                ImGui::TableNextRow();
                ImGui::TableNextColumn();
                ImGui::TextUnformatted(feature.id.c_str());
                ImGui::TableNextColumn();
                ImGui::TextColored(
                    feature.available ? Color(context.success_color) : Color(context.warning_color),
                    "%s", context.text(feature.available ? MessageId::PluginsTabAvailable
                                                         : MessageId::CommonUnavailable));
                ImGui::TableNextColumn();
                ImGui::TextUnformatted(context.text(feature.validated
                    ? MessageId::PluginsValidated
                    : MessageId::PluginsMissing));
                if (!context.compact) {
                    ImGui::TableNextColumn();
                    ImGui::TextWrapped("%s", feature.reason.empty() ? "-" : feature.reason.c_str());
                }
            }
            ImGui::EndTable();
        }
    }
    ImGui::Spacing();
    ImGui::TextUnformatted(context.text(MessageId::PluginsPublishedServices));
    if (compatibility.services.empty()) {
        ImGui::TextDisabled("%s", context.text(MessageId::PluginsNoPublishedServices));
    } else {
        for (const auto& service : compatibility.services) {
            ImGui::Separator();
            ImGui::TextUnformatted(service.id.c_str());
            ImGui::SameLine();
            ImGui::TextDisabled("v%u", service.version);
        }
    }
}

void DrawBuildPanel(
    const PlatformHostPageContext& context, const CompatibilityPageOptions& options) {
    const auto& compatibility = context.compatibility;
    ImGui::TextUnformatted(context.text(MessageId::PluginsBuildDetails));
    const char* table_id = options.build_table_id.empty()
        ? "PlatformUeBuild" : options.build_table_id.c_str();
    if (ImGui::BeginTable(table_id, 2,
            ImGuiTableFlags_RowBg | ImGuiTableFlags_BordersInnerH |
            ImGuiTableFlags_SizingStretchProp)) {
        const auto row = [&context](const char* label, const std::string& value) {
            ImGui::TableNextRow();
            ImGui::TableNextColumn();
            ImGui::TextDisabled("%s", label);
            ImGui::TableNextColumn();
            ImGui::TextWrapped("%s", value.empty()
                ? context.text(MessageId::CommonUnavailable) : value.c_str());
        };
        row(context.text(MessageId::PluginsBuildId), compatibility.build_id);
        row(context.text(MessageId::PluginsProfileSource), compatibility.profile_source);
        row(context.text(MessageId::PluginsProfileHash), compatibility.profile_hash);
        row(context.text(MessageId::PluginsResolverReason), compatibility.reason);
        ImGui::EndTable();
    }
}

void DrawCompatibility(
    const PlatformHostPageContext& context, const CompatibilityPageOptions& options) {
    const auto& compatibility = context.compatibility;
    ImGui::TextUnformatted(ResolveTitle(context, options));
    ImGui::TextDisabled("%s", context.text(MessageId::DeveloperExactBuildHint));
    ImGui::Separator();
    const std::array<std::string_view, 1> level_arguments{
        CompatibilityLevelName(context, compatibility.level, options)};
    const std::string level = context.format(MessageId::DeveloperLevel, level_arguments);
    ImGui::TextUnformatted(level.c_str());
    const std::string_view reason = compatibility.reason.empty()
        ? context.text(MessageId::DeveloperNoCompatibilityProvider)
        : std::string_view{compatibility.reason};
    const std::array<std::string_view, 1> reason_arguments{reason};
    const std::string reason_text = context.format(MessageId::DeveloperReason, reason_arguments);
    ImGui::TextWrapped("%s", reason_text.c_str());
    ImGui::Spacing();
    if (context.compact) {
        DrawFeatureMatrix(context, options);
        DrawBuildPanel(context, options);
    } else {
        const char* table_id = options.columns_table_id.empty()
            ? "PlatformDeveloperUeColumns" : options.columns_table_id.c_str();
        if (ImGui::BeginTable(table_id, 2, ImGuiTableFlags_SizingStretchProp)) {
            ImGui::TableSetupColumn(context.text(MessageId::DeveloperMatrix),
                ImGuiTableColumnFlags_WidthStretch, 2.0f);
            ImGui::TableSetupColumn(context.text(MessageId::DeveloperBuild),
                ImGuiTableColumnFlags_WidthStretch, 1.0f);
            ImGui::TableNextRow();
            ImGui::TableNextColumn();
            DrawFeatureMatrix(context, options);
            ImGui::TableNextColumn();
            DrawBuildPanel(context, options);
            ImGui::EndTable();
        }
    }
    ImGui::Separator();
    ImGui::TextUnformatted(context.text(MessageId::DeveloperRawProfileJson));
    if (!context.profile_json) {
        ImGui::TextDisabled("%s", context.text(MessageId::DeveloperProfileUnavailable));
        return;
    }
    const std::string profile = context.profile_json();
    if (profile.empty()) {
        ImGui::TextDisabled("%s", context.text(MessageId::DeveloperProfileUnavailable));
        return;
    }
    ImGui::TextWrapped("%s", profile.c_str());
}

class UePlatformHostPageProvider final : public AdapterPlatformHostPageProvider {
public:
    explicit UePlatformHostPageProvider(CompatibilityPageOptions options)
        : options_(std::move(options)) {
        required_features_.reserve(options_.required_features.size());
        for (const auto& feature : options_.required_features) required_features_.push_back(feature);
    }

    EngineCompatibilitySnapshot CaptureFrameCompatibility(
        std::vector<AvailableServiceVersion> services) override {
        auto snapshot = options_.compatibility ? options_.compatibility()
            : BuildCompatibilitySnapshot({}, {}, {}, {}, required_features_);
        snapshot.services = std::move(services);
        if (!options_.compatibility) snapshot.reason = options_.missing_provider_reason;
        NormalizeCompatibilitySnapshot(snapshot, required_features_);
        return snapshot;
    }

    const char* CompatibilityTitle(const PlatformHostPageContext& context) const noexcept override {
        return ResolveTitle(context, options_);
    }

    const char* DeveloperCompatibilityTitle(
        const PlatformHostPageContext& context) const noexcept override {
        return ResolveDeveloperTitle(context, options_);
    }

    void DrawCompatibilityPage(const PlatformHostPageContext& context, bool developer_page) override {
        static_cast<void>(developer_page);
        DrawCompatibility(context, options_);
    }

    void OnHostServicesPublished(PluginManager& plugins) override {
        if (options_.host_services_published) options_.host_services_published(plugins);
    }

    void OnHostServicesRevoked(PluginManager& plugins) override {
        if (options_.host_services_revoked) options_.host_services_revoked(plugins);
    }

private:
    CompatibilityPageOptions options_;
    std::vector<std::string_view> required_features_;
};

}  // namespace

std::shared_ptr<IPlatformHostPageProvider> CreateUePlatformHostPageProvider(
    CompatibilityPageOptions options) {
    return std::make_shared<UePlatformHostPageProvider>(std::move(options));
}

std::shared_ptr<IPlatformHostPageProvider> CreateUeRuntimePageProvider(
    std::shared_ptr<UeProfileRuntime> profile_runtime,
    CompatibilityPageOptions options) {
    if (profile_runtime != nullptr) {
        if (options.required_features.empty()) {
            options.required_features = profile_runtime->RequiredFeatures();
        }
        if (!options.compatibility) {
            options.compatibility = [runtime = std::move(profile_runtime)] {
                return runtime->CompatibilitySnapshot();
            };
        }
    }
    return CreateUePlatformHostPageProvider(std::move(options));
}

}  // namespace ue
ABC_NAMESPACE_END
