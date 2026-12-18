#include <abc/unity/unity_platform_host_page_provider.hpp>
#include <abc/adapter_service_registry.hpp>
#include <abc/i18n.hpp>
#include <abc/obfuscated_literal.hpp>
#include <imgui.h>
#include <array>
#include <span>
#include <utility>

ABC_NAMESPACE_BEGIN
namespace unity {
namespace {
class UnityPlatformHostPageProvider final : public abc::IPlatformHostPageProvider {
public:
    explicit UnityPlatformHostPageProvider(UnityCompatibilityProvider provider)
        : provider_(std::move(provider)) {}
    abc::EngineCompatibilitySnapshot CaptureCompatibility(
        std::vector<abc::AvailableServiceVersion>) override {
        std::vector<abc::AvailableServiceVersion> services;
        for (const auto& service : ProcessAdapterServices().Snapshot())
            services.push_back({service.id, service.version});
        auto snapshot = provider_ ? provider_() : BuildUnityCompatibilitySnapshot({});
        snapshot.services = std::move(services);
        if (!provider_) snapshot.reason = "UNITY compatibility provider is not published by this host";
        return snapshot;
    }
    const char* CompatibilityTitle(const abc::PlatformHostPageContext& context) const noexcept override {
        return Text(context, abc::MessageId::ShellRouteUnityCompatibility);
    }
    const char* DeveloperCompatibilityTitle(const abc::PlatformHostPageContext& context) const noexcept override {
        return Text(context, abc::MessageId::DeveloperPanelUnityProfile);
    }
    void DrawCompatibilityPage(const abc::PlatformHostPageContext& context, bool developer_page) override {
        if (developer_page) DrawDeveloperUnityCompatibility(context);
        else DrawUnityRuntimeDiagnostics(context);
    }
    void DrawRuntimeDiagnostics(const abc::PlatformHostPageContext& context) override {
        DrawUnityRuntimeDiagnostics(context);
    }
private:
    static const char* Text(const abc::PlatformHostPageContext& context, abc::MessageId id) noexcept {
        return context.text(id);
    }
    static std::string Format(const abc::PlatformHostPageContext& context, abc::MessageId id,
        std::span<const std::string_view> arguments) { return context.format(id, arguments); }
    static ImVec4 SuccessColor(const abc::PlatformHostPageContext& context) noexcept {
        const auto& c = context.success_color; return {c[0], c[1], c[2], c[3]};
    }
    static ImVec4 WarningColor(const abc::PlatformHostPageContext& context) noexcept {
        const auto& c = context.warning_color; return {c[0], c[1], c[2], c[3]};
    }
    static const char* UnityLevelName(const abc::PlatformHostPageContext& context, UnityCompatibilityLevel level) noexcept {
        switch (level) {
        case UnityCompatibilityLevel::Unknown:
            return Text(context, abc::MessageId::CommonUnknown);
        case UnityCompatibilityLevel::CoreOnly:
            return Text(context, abc::MessageId::UnityLevelCoreOnly);
        case UnityCompatibilityLevel::Partial:
            return Text(context, abc::MessageId::UnityLevelPartial);
        case UnityCompatibilityLevel::Supported:
            return Text(context, abc::MessageId::UnityLevelSupported);
        }
        return Text(context, abc::MessageId::CommonUnknown);
    }

    static void DrawUnityRuntimeDiagnostics(const abc::PlatformHostPageContext& context) {
        const auto& compatibility = context.compatibility;
        ImGui::TextColored(compatibility.level == UnityCompatibilityLevel::Supported
                ? SuccessColor(context) : WarningColor(context), "%s", UnityLevelName(context, compatibility.level));
        if (!compatibility.reason.empty()) ImGui::TextWrapped("%s", compatibility.reason.c_str());
        ImGui::Spacing();
        DrawUnityFeatureMatrix(context);
        ImGui::Spacing();
        DrawUnityBuildPanel(context);
    }

    static void DrawUnityFeatureMatrix(const abc::PlatformHostPageContext& context) {
        const auto& compatibility = context.compatibility;
        ImGui::TextUnformatted(Text(context, abc::MessageId::PluginsFeatureMatrix));
        if (compatibility.features.empty()) {
            ImGui::TextDisabled("%s", Text(context, abc::MessageId::PluginsFeatureProviderMissing));
        } else {
            const int columns = context.compact ? 3 : 4;
            if (ImGui::BeginTable("PlatformUnityFeatures", columns,
                    ImGuiTableFlags_RowBg | ImGuiTableFlags_Borders | ImGuiTableFlags_SizingStretchProp)) {
                ImGui::TableSetupColumn(Text(context, abc::MessageId::CommonFeature),
                    ImGuiTableColumnFlags_WidthStretch, 1.0f);
                ImGui::TableSetupColumn(Text(context, abc::MessageId::CommonAvailability),
                    ImGuiTableColumnFlags_WidthFixed, 96.0f);
                ImGui::TableSetupColumn(Text(context, abc::MessageId::CommonValidation),
                    ImGuiTableColumnFlags_WidthFixed, 88.0f);
                if (!context.compact) {
                    ImGui::TableSetupColumn(Text(context, abc::MessageId::CommonReason),
                        ImGuiTableColumnFlags_WidthStretch, 1.2f);
                }
                ImGui::TableHeadersRow();
                for (const auto& feature : compatibility.features) {
                    ImGui::TableNextRow();
                    ImGui::TableNextColumn();
                    ImGui::TextUnformatted(feature.id.c_str());
                    ImGui::TableNextColumn();
                    if (!feature.attempted) {
                        ImGui::TextDisabled("%s", Text(context, abc::MessageId::PluginsValidationOnDemand));
                    } else {
                        ImGui::TextColored(feature.available ? SuccessColor(context) : WarningColor(context),
                            "%s", Text(context, feature.available ? abc::MessageId::PluginsTabAvailable
                                                         : abc::MessageId::CommonUnavailable));
                    }
                    ImGui::TableNextColumn();
                    ImGui::TextUnformatted(Text(context, !feature.attempted
                        ? abc::MessageId::PluginsNotValidated : feature.validated
                        ? abc::MessageId::PluginsValidated
                        : abc::MessageId::PluginsMissing));
                    if (!context.compact) {
                        ImGui::TableNextColumn();
                        ImGui::TextWrapped("%s", feature.reason.empty() ? "-" : feature.reason.c_str());
                    }
                }
                ImGui::EndTable();
            }
        }
        ImGui::Spacing();
        ImGui::TextUnformatted(Text(context, abc::MessageId::PluginsPublishedServices));
        if (compatibility.services.empty()) {
            ImGui::TextDisabled("%s", Text(context, abc::MessageId::PluginsNoPublishedServices));
        } else {
            for (const auto& service : compatibility.services) {
                ImGui::Separator();
                ImGui::TextUnformatted(service.id.c_str());
                ImGui::SameLine();
                ImGui::TextDisabled("v%u", service.version);
            }
        }
    }

    static void DrawUnityBuildPanel(const abc::PlatformHostPageContext& context) {
        const auto& compatibility = context.compatibility;
        ImGui::TextUnformatted(Text(context, abc::MessageId::PluginsBuildDetails));
        if (ImGui::BeginTable("PlatformUnityBuild", 2,
                ImGuiTableFlags_RowBg | ImGuiTableFlags_Borders | ImGuiTableFlags_SizingStretchProp)) {
            const auto row = [&context](const char* label, const std::string& value) {
                ImGui::TableNextRow();
                ImGui::TableNextColumn();
                ImGui::TextDisabled("%s", label);
                ImGui::TableNextColumn();
                ImGui::TextWrapped("%s", value.empty()
                    ? Text(context, abc::MessageId::CommonUnavailable) : value.c_str());
            };
            row(Text(context, abc::MessageId::PluginsBuildId), compatibility.build_id);
            row(Text(context, abc::MessageId::PluginsProfileSource), compatibility.profile_source);
            row(Text(context, abc::MessageId::PluginsProfileHash), compatibility.profile_hash);
            row(Text(context, abc::MessageId::PluginsResolverReason), compatibility.reason);
            ImGui::EndTable();
        }
    }

    static void DrawDeveloperUnityCompatibility(const abc::PlatformHostPageContext& context) {
        const auto& compatibility = context.compatibility;
        ImGui::TextUnformatted(Text(context, abc::MessageId::ShellRouteUnityCompatibility));
        ImGui::TextDisabled("%s", Text(context, abc::MessageId::DeveloperExactBuildHint));
        ImGui::Separator();
        const std::array<std::string_view, 1> level_arguments{
            UnityLevelName(context, compatibility.level)};
        const std::string level = Format(context, abc::MessageId::DeveloperLevel, level_arguments);
        ImGui::TextUnformatted(level.c_str());
        const std::string_view reason = compatibility.reason.empty()
            ? Text(context, abc::MessageId::DeveloperNoCompatibilityProvider)
            : std::string_view{compatibility.reason};
        const std::array<std::string_view, 1> reason_arguments{reason};
        const std::string reason_text =
            Format(context, abc::MessageId::DeveloperReason, reason_arguments);
        ImGui::TextWrapped("%s", reason_text.c_str());
        ImGui::Spacing();
        if (context.compact) {
            DrawUnityFeatureMatrix(context);
            DrawUnityBuildPanel(context);
        } else if (ImGui::BeginTable("PlatformDeveloperUnityColumns", 2,
                       ImGuiTableFlags_SizingStretchProp)) {
            ImGui::TableSetupColumn(Text(context, abc::MessageId::DeveloperMatrix),
                ImGuiTableColumnFlags_WidthStretch, 2.0f);
            ImGui::TableSetupColumn(Text(context, abc::MessageId::DeveloperBuild),
                ImGuiTableColumnFlags_WidthStretch, 1.0f);
            ImGui::TableNextRow();
            ImGui::TableNextColumn();
            DrawUnityFeatureMatrix(context);
            ImGui::TableNextColumn();
            DrawUnityBuildPanel(context);
            ImGui::EndTable();
        }
        ImGui::Separator();
        ImGui::TextUnformatted(Text(context, abc::MessageId::DeveloperRawProfileJson));
        if (!context.profile_json) {
            ImGui::TextDisabled("%s", Text(context, abc::MessageId::DeveloperProfileUnavailable));
            return;
        }
        const std::string profile = context.profile_json();
        if (profile.empty()) {
            ImGui::TextDisabled("%s", Text(context, abc::MessageId::DeveloperProfileUnavailable));
            return;
        }
        ImGui::TextWrapped("%s", profile.c_str());
    }

    UnityCompatibilityProvider provider_;
};
}
std::shared_ptr<abc::IPlatformHostPageProvider> CreateUnityPlatformHostPageProvider(
    UnityCompatibilityProvider provider) {
    return std::make_shared<UnityPlatformHostPageProvider>(std::move(provider));
}
}
ABC_NAMESPACE_END
