#pragma once
#include <abc/engine_compatibility.hpp>
#include <abc/i18n.hpp>
#include <array>
#include <chrono>
#include <functional>
#include <span>
#include <string>
#include <string_view>
#include <utility>

ABC_NAMESPACE_BEGIN
class PluginManager;

struct PlatformHostPageContext {
    const EngineCompatibilitySnapshot& compatibility;
    bool compact{};
    float ui_scale{1.0f};
    std::array<float, 4> success_color{};
    std::array<float, 4> warning_color{};
    std::function<const char*(MessageId)> text;
    std::function<std::string(MessageId, std::span<const std::string_view>)> format;
    std::function<std::string()> profile_json;
    // Mutations are submitted to Lifecycle; drawing only consumes snapshots.
    std::function<std::uint32_t(std::function<void()>)> lifecycle_post;
};

struct PlatformHostPageDescriptor {
    std::string id;
    std::string title;
    bool developer_only{};
};

class IPlatformHostPageProvider {
public:
    virtual ~IPlatformHostPageProvider() = default;
    virtual EngineCompatibilitySnapshot CaptureCompatibility(
        std::vector<AvailableServiceVersion> services) = 0;
    virtual const char* CompatibilityTitle(const PlatformHostPageContext&) const noexcept = 0;
    virtual const char* DeveloperCompatibilityTitle(const PlatformHostPageContext& context) const noexcept {
        return CompatibilityTitle(context);
    }
    virtual void DrawCompatibilityPage(const PlatformHostPageContext&, bool developer_page) = 0;
    // Empty by default: a product contributes only the pages it actually owns.
    virtual std::vector<PlatformHostPageDescriptor> Pages() const { return {}; }
    virtual bool DrawPage(std::string_view, const PlatformHostPageContext&) { return false; }
    // Product-only host actions (for example an in-game menu bridge) stay here.
    virtual void OnHostServicesPublished(PluginManager&) {}
    virtual void OnHostServicesRevoked(PluginManager&) {}
    virtual void DrawRuntimeDiagnostics(const PlatformHostPageContext&) {}
    // The host has already sampled this frame, including an empty registry.
    virtual EngineCompatibilitySnapshot CaptureFrameCompatibility(
        std::vector<AvailableServiceVersion> services) {
        return CaptureCompatibility(std::move(services));
    }
};

class AdapterPlatformHostPageProvider : public IPlatformHostPageProvider {
public:
    // Standalone callers can still ask for the current registry with {}.
    EngineCompatibilitySnapshot CaptureCompatibility(std::vector<AvailableServiceVersion> services) final;
    EngineCompatibilitySnapshot CaptureFrameCompatibility(std::vector<AvailableServiceVersion> services) override = 0;
};

struct PlatformHostGameTickSource {
    std::function<void(std::function<void(double)>)> set_callback;
    std::function<bool(std::chrono::milliseconds)> clear_callback;
    [[nodiscard]] explicit operator bool() const noexcept { return bool(set_callback) && bool(clear_callback); }
};
ABC_NAMESPACE_END
