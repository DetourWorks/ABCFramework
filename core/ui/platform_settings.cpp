#include <abc/brand_config.hpp>
#include "abc/platform_settings.hpp"
#include <abc/menu_keys.hpp>

#include "abc/reliable_storage.hpp"

#include <Windows.h>
#include <nlohmann/json.hpp>

#include <algorithm>
#include <array>
#include <cmath>
#include <cstddef>
#include <mutex>
#include <cstdint>
#include <stdexcept>
#include <span>
#include <string>
#include <utility>

ABC_NAMESPACE_BEGIN
namespace {

constexpr std::wstring_view kSettingsPath = L"config/platform-settings.json";
[[nodiscard]] std::wstring AnalyzerConfigPath() { return ABC_TEXT(ABC_BRAND_CONFIG_INI_W); }
constexpr std::size_t kMaximumSettingsBytes = 64U * 1024U;
constexpr int kSettingsSchemaVersion = ABC_UI_SETTINGS_SCHEMA_VERSION;
constexpr std::uint32_t kLegacyInterfaceScaleMinimumPercent = 75;
constexpr std::uint64_t kLastSettingsRevision = UINT64_MAX - 1;

// Persist only revisions the reader accepts, including during schema migration.
constexpr std::uint64_t NextSettingsRevision(std::uint64_t current) noexcept {
    return current == kLastSettingsRevision ? 1 : current + 1;
}

LanguagePreference ReadLanguagePreference(const std::filesystem::path& path) noexcept {
    std::array<wchar_t, 32> buffer{};
    GetPrivateProfileStringW(L"Platform", L"Language", L"auto", buffer.data(),
        static_cast<DWORD>(buffer.size()), path.c_str());
    const std::wstring_view value(buffer.data());
    if (value == L"auto") return LanguagePreference::Auto;
    if (value == L"zh-CN") return LanguagePreference::ZhCn;
#if ABC_I18N_ENABLE_ZH_TW
    if (value == L"zh-TW") return LanguagePreference::ZhTw;
#endif
    return LanguagePreference::EnUs;
}

const wchar_t* LanguagePreferenceWide(const LanguagePreference value) noexcept {
    switch (value) {
    case LanguagePreference::Auto: return L"auto";
    case LanguagePreference::EnUs: return L"en-US";
    case LanguagePreference::ZhCn: return L"zh-CN";
#if ABC_I18N_ENABLE_ZH_TW
    case LanguagePreference::ZhTw: return L"zh-TW";
#endif
    }
    return nullptr;
}

bool WriteLanguagePreference(
    const std::filesystem::path& path, const LanguagePreference value) noexcept {
    const wchar_t* const text = LanguagePreferenceWide(value);
    return text != nullptr &&
        WritePrivateProfileStringW(L"Platform", L"Language", text, path.c_str()) != FALSE;
}

bool WriteMenuKey(
    const std::filesystem::path& path, const wchar_t* key, const std::uint32_t value) noexcept {
    const std::wstring text = std::to_wstring(value);
    return WritePrivateProfileStringW(
        L"Platform", key, text.c_str(), path.c_str()) != FALSE;
}

PlatformInputCapturePolicy ParseCapturePolicy(const std::string_view value) noexcept {
    return value == "menu-open"
        ? PlatformInputCapturePolicy::MenuOpen
        : PlatformInputCapturePolicy::Automatic;
}

PlatformUpdateChannel ParseUpdateChannel(const std::string_view value) noexcept {
    if (value == "preview") return PlatformUpdateChannel::Preview;
    if (value == "nightly") return PlatformUpdateChannel::Nightly;
    return PlatformUpdateChannel::Stable;
}

PlatformMinimumLogLevel ParseLogLevel(const std::string_view value) noexcept {
    if (value == "trace") return PlatformMinimumLogLevel::Trace;
    if (value == "debug") return PlatformMinimumLogLevel::Debug;
    if (value == "warning") return PlatformMinimumLogLevel::Warning;
    if (value == "error") return PlatformMinimumLogLevel::Error;
    return PlatformMinimumLogLevel::Info;
}

nlohmann::json SerializeColor(const PlatformUiColor& color) {
    return nlohmann::json::array({color.red, color.green, color.blue});
}

void ReadColorValue(
    const nlohmann::json& values, const char* id, PlatformUiColor& output) {
    const auto found = values.find(id);
    if (found == values.end()) return;
    if (!found->is_array() || found->size() != 3U) {
        throw std::invalid_argument("custom palette color must contain three channels");
    }
    output = {
        found->at(0).get<float>(),
        found->at(1).get<float>(),
        found->at(2).get<float>(),
        1.0f};
}

bool IsValidColor(const PlatformUiColor& color) noexcept {
    return std::isfinite(color.red) && color.red >= 0.0f && color.red <= 1.0f &&
        std::isfinite(color.green) && color.green >= 0.0f && color.green <= 1.0f &&
        std::isfinite(color.blue) && color.blue >= 0.0f && color.blue <= 1.0f;
}

nlohmann::json Serialize(
    const PlatformSettingsValues& values,
    const std::uint64_t revision,
    const std::string_view last_route) {
    return {
        {"schemaVersion", kSettingsSchemaVersion},
        {"revision", revision},
        {"lastRoute", last_route},
        {"values", {
            {"interface.palette", ToString(values.interface_palette)},
            {"interface.custom_accent", SerializeColor(values.interface_custom_colors.accent)},
            {"interface.custom_text", SerializeColor(values.interface_custom_colors.text)},
            {"interface.custom_window_background",
                SerializeColor(values.interface_custom_colors.window_background)},
            {"interface.custom_child_background",
                SerializeColor(values.interface_custom_colors.child_background)},
            {"interface.custom_border", SerializeColor(values.interface_custom_colors.border)},
            {"interface.scale_percent", values.interface_scale_percent},
            {"interface.opacity_percent", values.interface_opacity_percent},
            {"interface.reduced_motion", values.interface_reduced_motion},
            {"interface.reduced_transparency", values.interface_reduced_transparency},
            {"interface.remember_last_route", values.interface_remember_last_route},
#if ABC_UI_HAS_HORIZONTAL_LAYOUT
            {"interface.horizontal_layout", values.interface_horizontal_layout},
#endif
            {"interface.notice_scrolled_version", values.interface_notice_scrolled_version},
            {"interface.notice_accepted_version", values.interface_notice_accepted_version},
            {"input.menu_toggle", values.input_menu_toggle},
            {"input.hide_all_toggle", values.input_hide_all_toggle},
            {"input.capture_policy", PlatformInputCapturePolicyName(values.input_capture_policy)},
            {"input.gamepad_navigation", values.input_gamepad_navigation},
            {"updates.channel", PlatformUpdateChannelName(values.updates_channel)},
            {"updates.automatic_check", values.updates_automatic_check},
            {"updates.include_disabled", values.updates_include_disabled},
            {"diagnostics.log_level", PlatformMinimumLogLevelName(values.diagnostics_log_level)},
            {"diagnostics.ring_capacity", values.diagnostics_ring_capacity},
            {"advanced.developer_mode", values.advanced_developer_mode},
            {"advanced.detailed_performance_diagnostics",
                values.advanced_detailed_performance_diagnostics},
        }},
    };
}

// nlohmann's arithmetic conversions truncate floats and wrap large integers.
// Check the stored number before deciding whether a migration may rewrite it.
std::uint64_t ReadUnsigned(const nlohmann::json& values, const char* id,
    const std::uint64_t fallback, const std::uint64_t maximum) {
    const auto found = values.find(id);
    if (found == values.end()) return fallback;
    if (!found->is_number_unsigned() || found->get<std::uint64_t>() > maximum) {
        throw std::invalid_argument(id);
    }
    return found->get<std::uint64_t>();
}

void ReadValue(const nlohmann::json& values, const char* id, std::uint32_t& output) {
    output = static_cast<std::uint32_t>(ReadUnsigned(values, id, output, UINT32_MAX));
}

void ReadValue(const nlohmann::json& values, const char* id, bool& output) {
    const auto found = values.find(id);
    if (found != values.end()) output = found->get<bool>();
}

bool IsKnownRoute(const std::string_view route) noexcept {
    return route == "plugins" || (!std::string_view{ABC_UI_SETTINGS_COMPATIBILITY_ROUTE}.empty() &&
        route == ABC_UI_SETTINGS_COMPATIBILITY_ROUTE) ||
        route == "diagnostics" || route == "settings";
}

}  // namespace

std::vector<PlatformSettingsValidationError> ValidatePlatformSettings(
    const PlatformSettingsValues& values) {
    std::vector<PlatformSettingsValidationError> errors;
#if ABC_UI_SETTINGS_SCHEMA_VERSION >= 2
    if (ParsePlatformUiPalette(ToString(values.interface_palette)) != values.interface_palette) {
        errors.push_back({"interface.palette", "Choose a supported interface palette."});
    }
#endif
    if (LanguagePreferenceWide(values.interface_language) == nullptr) {
        errors.push_back({"interface.language",
#if ABC_I18N_ENABLE_ZH_TW
            "Choose auto, en-US, zh-CN, or zh-TW."});
#else
            "Choose auto, en-US, or zh-CN."});
#endif
    }
    const auto validate_color = [&](const char* id, const PlatformUiColor& color) {
        if (!IsValidColor(color)) {
            errors.push_back({id, "Use RGB channels from 0.0 to 1.0."});
        }
    };
    validate_color("interface.custom_accent", values.interface_custom_colors.accent);
    validate_color("interface.custom_text", values.interface_custom_colors.text);
    validate_color("interface.custom_window_background",
        values.interface_custom_colors.window_background);
    validate_color("interface.custom_child_background",
        values.interface_custom_colors.child_background);
    validate_color("interface.custom_border", values.interface_custom_colors.border);
    const auto range_step = [&](const char* id, const std::uint32_t value,
                                const std::uint32_t minimum, const std::uint32_t maximum,
                                const std::uint32_t step, const char* message) {
        if (value < minimum || value > maximum || (value - minimum) % step != 0) {
            errors.push_back({id, message});
        }
    };
    range_step("interface.scale_percent", values.interface_scale_percent,
        kPlatformInterfaceScaleMinimumPercent, kPlatformInterfaceScaleMaximumPercent,
        kPlatformInterfaceScaleStepPercent,
        "Use a value from 100 to 200 in steps of 5.");
    range_step("interface.opacity_percent", values.interface_opacity_percent,
        10, 100, 5, "Use a value from 10 to 100 in steps of 5.");
    if (!IsMenuKeyValid(values.input_menu_toggle)) {
        errors.push_back({"input.menu_toggle",
            "Choose a keyboard key that is not Escape, a modifier, or a mouse button."});
    }
    if (!IsMenuKeyValid(values.input_hide_all_toggle)) {
        errors.push_back({"input.hide_all_toggle",
            "Choose a keyboard key that is not Escape, a modifier, or a mouse button."});
    } else if (values.input_hide_all_toggle == values.input_menu_toggle) {
        errors.push_back({"input.hide_all_toggle", "Choose different keys for menu toggle and hide all."});
    }
    range_step("diagnostics.ring_capacity", values.diagnostics_ring_capacity,
        1000, 100000, 1000, "Use 1,000 to 100,000 records in steps of 1,000.");
    return errors;
}

std::string_view PlatformInputCapturePolicyName(
    const PlatformInputCapturePolicy value) noexcept {
    switch (value) {
    case PlatformInputCapturePolicy::Automatic: return "automatic";
    case PlatformInputCapturePolicy::MenuOpen: return "menu-open";
    }
    return "automatic";
}

std::string_view PlatformUpdateChannelName(const PlatformUpdateChannel value) noexcept {
    switch (value) {
    case PlatformUpdateChannel::Stable: return "stable";
    case PlatformUpdateChannel::Preview: return "preview";
    case PlatformUpdateChannel::Nightly: return "nightly";
    }
    return "stable";
}

std::string_view PlatformMinimumLogLevelName(
    const PlatformMinimumLogLevel value) noexcept {
    switch (value) {
    case PlatformMinimumLogLevel::Trace: return "trace";
    case PlatformMinimumLogLevel::Debug: return "debug";
    case PlatformMinimumLogLevel::Info: return "info";
    case PlatformMinimumLogLevel::Warning: return "warning";
    case PlatformMinimumLogLevel::Error: return "error";
    }
    return "info";
}

class PlatformSettingsStore::Impl final {
public:
    explicit Impl(std::filesystem::path runtime_root)
        : runtime_root_(std::move(runtime_root)), storage_(runtime_root_.native()) {}

    bool Start() {
        std::scoped_lock writer(writer_mutex_);
        PlatformSettingsSnapshot loaded;
        const bool started = Load(loaded);
        std::scoped_lock publish(snapshot_mutex_);
        snapshot_ = std::move(loaded);
        return started;
    }

private:
    bool Load(PlatformSettingsSnapshot& loaded) {
        const LanguagePreference configured_language = ReadLanguagePreference(
            runtime_root_ / AnalyzerConfigPath());
        loaded.values.interface_language = configured_language;
        const MenuKeyOverrides keys(runtime_root_ / AnalyzerConfigPath());
        loaded.revision = 1;
        loaded.reason.clear();
        const StorageResult initialized = storage_.InitializationResult();
        if (!initialized) {
            keys.Apply(loaded.values.input_menu_toggle, loaded.values.input_hide_all_toggle);
            loaded.reason = "settings storage is unavailable";
            return false;
        }

        const StorageReadResult read = storage_.Read(kSettingsPath, kMaximumSettingsBytes);
        if (!read) {
            keys.Apply(loaded.values.input_menu_toggle, loaded.values.input_hide_all_toggle);
            if (read.result.win32_error == ERROR_FILE_NOT_FOUND ||
                read.result.win32_error == ERROR_PATH_NOT_FOUND) {
                loaded.ready = true;
                loaded.reason = "using default settings";
                return true;
            }
            loaded.reason = "settings file could not be read";
            return false;
        }

        try {
            const std::string text(
                reinterpret_cast<const char*>(read.bytes.data()), read.bytes.size());
            // The parser treats a raw NUL as EOF. Never migrate a partial document.
            if (text.find('\0') != std::string::npos) {
                throw std::invalid_argument("platform settings contain a raw NUL byte");
            }
            nlohmann::json document = nlohmann::json::parse(text);
            const auto schema_version = ReadUnsigned(document, "schemaVersion", 0, UINT32_MAX);
            if (!document.is_object() || (schema_version != 1 && schema_version != kSettingsSchemaVersion) ||
                !document.contains("values") || !document.at("values").is_object()) {
                throw nlohmann::json::type_error::create(
                    302, "platform settings document has an unsupported shape", &document);
            }
            const nlohmann::json& values = document.at("values");
            // Schema 1 predates Naiwa. Switch existing installations once, then
            // honor any palette the user chooses in the current schema.
            if (schema_version == kSettingsSchemaVersion) {
                loaded.values.interface_palette = ParsePlatformUiPalette(
                    values.value("interface.palette", std::string{"naiwa"}));
            }
            ReadColorValue(values, "interface.custom_accent",
                loaded.values.interface_custom_colors.accent);
            ReadColorValue(values, "interface.custom_text",
                loaded.values.interface_custom_colors.text);
            ReadColorValue(values, "interface.custom_window_background",
                loaded.values.interface_custom_colors.window_background);
            ReadColorValue(values, "interface.custom_child_background",
                loaded.values.interface_custom_colors.child_background);
            ReadColorValue(values, "interface.custom_border",
                loaded.values.interface_custom_colors.border);
            ReadValue(values, "interface.scale_percent", loaded.values.interface_scale_percent);
            if (loaded.values.interface_scale_percent >=
                    kLegacyInterfaceScaleMinimumPercent &&
                loaded.values.interface_scale_percent <
                    kPlatformInterfaceScaleMinimumPercent &&
                (loaded.values.interface_scale_percent -
                    kLegacyInterfaceScaleMinimumPercent) %
                        kPlatformInterfaceScaleStepPercent == 0) {
                loaded.values.interface_scale_percent =
                    kPlatformInterfaceScaleMinimumPercent;
            }
            ReadValue(values, "interface.opacity_percent", loaded.values.interface_opacity_percent);
            ReadValue(values, "interface.reduced_motion", loaded.values.interface_reduced_motion);
            ReadValue(values, "interface.reduced_transparency", loaded.values.interface_reduced_transparency);
            ReadValue(values, "interface.remember_last_route", loaded.values.interface_remember_last_route);
#if ABC_UI_HAS_HORIZONTAL_LAYOUT
            ReadValue(values, "interface.horizontal_layout", loaded.values.interface_horizontal_layout);
#endif
            ReadValue(values, "interface.notice_scrolled_version", loaded.values.interface_notice_scrolled_version);
            ReadValue(values, "interface.notice_accepted_version", loaded.values.interface_notice_accepted_version);
            // An explicit valid INI binding takes precedence over the persisted fallback.
            if (!keys.toggle) {
                ReadValue(values, "input.menu_toggle", loaded.values.input_menu_toggle);
            }
            if (!keys.hide_all) {
                ReadValue(values, "input.hide_all_toggle", loaded.values.input_hide_all_toggle);
            }
            keys.Apply(loaded.values.input_menu_toggle, loaded.values.input_hide_all_toggle);
            ReadValue(values, "input.gamepad_navigation", loaded.values.input_gamepad_navigation);
            ReadValue(values, "updates.automatic_check", loaded.values.updates_automatic_check);
            ReadValue(values, "updates.include_disabled", loaded.values.updates_include_disabled);
            ReadValue(values, "diagnostics.ring_capacity", loaded.values.diagnostics_ring_capacity);
            ReadValue(values, "advanced.developer_mode", loaded.values.advanced_developer_mode);
            ReadValue(values, "advanced.detailed_performance_diagnostics",
                loaded.values.advanced_detailed_performance_diagnostics);
            loaded.values.input_capture_policy = ParseCapturePolicy(
                values.value("input.capture_policy", std::string{"automatic"}));
            loaded.values.updates_channel = ParseUpdateChannel(
                values.value("updates.channel", std::string{"stable"}));
            loaded.values.diagnostics_log_level = ParseLogLevel(
                values.value("diagnostics.log_level", std::string{"info"}));
            loaded.revision = (std::max)(
                std::uint64_t{1}, ReadUnsigned(document, "revision", 1, kLastSettingsRevision));
            const std::string route = document.value("lastRoute", std::string{"plugins"});
            if (IsKnownRoute(route)) loaded.last_route = route;
            const auto errors = ValidatePlatformSettings(loaded.values);
            if (!errors.empty()) throw std::invalid_argument(errors.front().message);
            if (schema_version < kSettingsSchemaVersion) {
                document["schemaVersion"] = kSettingsSchemaVersion;
                document["values"]["interface.palette"] = "naiwa";
                loaded.revision = NextSettingsRevision(loaded.revision);
                document["revision"] = loaded.revision;
                const std::string migrated = document.dump(2);
                if (!storage_.WriteAtomic(kSettingsPath,
                        std::as_bytes(std::span(migrated.data(), migrated.size())))) {
                    loaded.reason = "default palette migration could not be written atomically";
                    return false;
                }
            }
            loaded.ready = true;
            loaded.reason.clear();
            return true;
        } catch (...) {
            loaded.values = {};
            loaded.values.interface_language = configured_language;
            keys.Apply(loaded.values.input_menu_toggle, loaded.values.input_hide_all_toggle);
            loaded.revision = 1;
            loaded.last_route = "plugins";
            loaded.ready = true;
            loaded.reason = "persisted settings were invalid; using defaults";
            return true;
        }
    }

public:
    PlatformSettingsSnapshot Snapshot() const {
        std::scoped_lock lock(snapshot_mutex_);
        return snapshot_;
    }

    PlatformSettingsApplyResult Apply(const PlatformSettingsApplyRequest& request) {
        std::scoped_lock writer(writer_mutex_);
        PlatformSettingsApplyResult result;
        result.snapshot = snapshot_;
        if (!snapshot_.ready) {
            result.code = PlatformSettingsApplyCode::ProviderUnavailable;
            result.message = snapshot_.reason;
            return result;
        }
        if (request.expected_revision != snapshot_.revision) {
            result.code = PlatformSettingsApplyCode::RevisionConflict;
            result.message = "settings changed after this draft was created";
            return result;
        }
        result.validation_errors = ValidatePlatformSettings(request.values);
        if (!result.validation_errors.empty()) {
            result.code = PlatformSettingsApplyCode::ValidationFailed;
            result.message = "one or more settings are invalid";
            return result;
        }

        auto values = request.values;
        // Publish the same choices and RGB-only colors that a restart will restore.
        values.input_capture_policy = ParseCapturePolicy(PlatformInputCapturePolicyName(values.input_capture_policy));
        values.updates_channel = ParseUpdateChannel(PlatformUpdateChannelName(values.updates_channel));
        values.diagnostics_log_level = ParseLogLevel(PlatformMinimumLogLevelName(values.diagnostics_log_level));
#if ABC_UI_SETTINGS_SCHEMA_VERSION < 2
        values.interface_palette = ParsePlatformUiPalette(ToString(values.interface_palette));
#endif
#if !ABC_UI_HAS_HORIZONTAL_LAYOUT
        values.interface_horizontal_layout = false;
#endif
        auto& colors = values.interface_custom_colors;
        colors.accent.alpha = colors.text.alpha = colors.window_background.alpha =
            colors.child_background.alpha = colors.border.alpha = 1.0f;
        // Notice progress is recorded separately without invalidating open settings drafts.
        values.interface_notice_accepted_version = snapshot_.values.interface_notice_accepted_version;
        values.interface_notice_scrolled_version = snapshot_.values.interface_notice_scrolled_version;
        const std::uint64_t revision = NextSettingsRevision(snapshot_.revision);
        const std::string text = Serialize(values, revision, snapshot_.last_route).dump(2);
        const auto bytes = std::as_bytes(std::span(text.data(), text.size()));
        const bool language_changed =
            request.values.interface_language != snapshot_.values.interface_language;
        const bool toggle_changed =
            request.values.input_menu_toggle != snapshot_.values.input_menu_toggle;
        const bool hide_all_changed =
            request.values.input_hide_all_toggle != snapshot_.values.input_hide_all_toggle;
        const std::filesystem::path config_path = runtime_root_ / AnalyzerConfigPath();
        if (language_changed &&
            !WriteLanguagePreference(config_path, request.values.interface_language)) {
            result.code = PlatformSettingsApplyCode::IoFailure;
            result.message = "language preference could not be written";
            return result;
        }
        if (toggle_changed && !WriteMenuKey(config_path, L"ToggleKey", request.values.input_menu_toggle)) {
            if (language_changed) {
                static_cast<void>(WriteLanguagePreference(
                    config_path, snapshot_.values.interface_language));
            }
            result.code = PlatformSettingsApplyCode::IoFailure;
            result.message = "menu toggle preference could not be written";
            return result;
        }
        if (hide_all_changed &&
            !WriteMenuKey(config_path, L"HideAllKey", request.values.input_hide_all_toggle)) {
            if (language_changed) {
                static_cast<void>(WriteLanguagePreference(config_path, snapshot_.values.interface_language));
            }
            if (toggle_changed) {
                static_cast<void>(WriteMenuKey(config_path, L"ToggleKey", snapshot_.values.input_menu_toggle));
            }
            result.code = PlatformSettingsApplyCode::IoFailure;
            result.message = "hide all preference could not be written";
            return result;
        }
        const StorageResult write = storage_.WriteAtomic(kSettingsPath, bytes);
        if (!write) {
            const bool language_rolled_back = !language_changed ||
                WriteLanguagePreference(config_path, snapshot_.values.interface_language);
            const bool toggle_rolled_back = !toggle_changed ||
                WriteMenuKey(config_path, L"ToggleKey", snapshot_.values.input_menu_toggle);
            const bool hide_all_rolled_back = !hide_all_changed ||
                WriteMenuKey(config_path, L"HideAllKey", snapshot_.values.input_hide_all_toggle);
            result.code = PlatformSettingsApplyCode::IoFailure;
            result.message = language_rolled_back && toggle_rolled_back && hide_all_rolled_back
                ? "settings could not be written atomically"
                : "settings write failed and the INI rollback also failed";
            return result;
        }
        std::scoped_lock publish(snapshot_mutex_);
        snapshot_.values = std::move(values);
        snapshot_.revision = revision;
        snapshot_.reason.clear();
        result.code = PlatformSettingsApplyCode::Applied;
        result.snapshot = snapshot_;
        result.message = "settings saved";
        return result;
    }

    bool RecordLastRoute(const std::string_view route) {
        if (!IsKnownRoute(route)) return false;
        std::scoped_lock writer(writer_mutex_);
        if (!snapshot_.ready || !snapshot_.values.interface_remember_last_route) return false;
        if (snapshot_.last_route == route) return true;
        const std::string text = Serialize(snapshot_.values, snapshot_.revision, route).dump(2);
        const auto bytes = std::as_bytes(std::span(text.data(), text.size()));
        if (!storage_.WriteAtomic(kSettingsPath, bytes)) return false;
        std::scoped_lock publish(snapshot_mutex_);
        snapshot_.last_route = route;
        return true;
    }

    bool RecordNoticeScrollCompletion(const std::uint32_t version, const bool acceptance = false) {
        if (version == 0) return false;
        std::scoped_lock writer(writer_mutex_);
        if (!snapshot_.ready) return false;
        auto values = snapshot_.values;
#if ABC_UI_NOTICE_PERSIST_SCROLL
        auto& progress = acceptance ? values.interface_notice_accepted_version
                                    : values.interface_notice_scrolled_version;
#else
        static_cast<void>(acceptance);
        auto& progress = values.interface_notice_accepted_version;
#endif
        if (progress >= version) return true;
        progress = version;
        const std::string text = Serialize(values, snapshot_.revision, snapshot_.last_route).dump(2);
        const auto bytes = std::as_bytes(std::span(text.data(), text.size()));
        if (!storage_.WriteAtomic(kSettingsPath, bytes)) return false;
        std::scoped_lock publish(snapshot_mutex_);
        snapshot_.values = std::move(values);
        return true;
    }

private:
    std::filesystem::path runtime_root_;
    ReliableStorage storage_;
    // Serialize read-modify-write operations, including INI rollback. Render
    // only takes snapshot_mutex_ and keeps seeing the last commit during I/O.
    std::mutex writer_mutex_;
    mutable std::mutex snapshot_mutex_;
    PlatformSettingsSnapshot snapshot_;
};

PlatformSettingsStore::PlatformSettingsStore(std::filesystem::path runtime_root)
    : impl_(std::make_unique<Impl>(std::move(runtime_root))) {}

PlatformSettingsStore::~PlatformSettingsStore() = default;

bool PlatformSettingsStore::Start() { return impl_->Start(); }

PlatformSettingsSnapshot PlatformSettingsStore::Snapshot() const { return impl_->Snapshot(); }

PlatformSettingsApplyResult PlatformSettingsStore::Apply(
    const PlatformSettingsApplyRequest& request) {
    return impl_->Apply(request);
}

bool PlatformSettingsStore::RecordLastRoute(const std::string_view route) {
    return impl_->RecordLastRoute(route);
}

bool PlatformSettingsStore::RecordNoticeAcceptance(const std::uint32_t version) {
    return impl_->RecordNoticeScrollCompletion(version, true);
}

bool PlatformSettingsStore::RecordNoticeScrollCompletion(const std::uint32_t version) {
    return impl_->RecordNoticeScrollCompletion(version);
}

ABC_NAMESPACE_END
