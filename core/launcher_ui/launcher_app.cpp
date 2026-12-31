#include <abc/launcher_ui/launcher_app.hpp>
#include <abc/launcher_ui/desktop_surface.hpp>

#include <abc/brand_abi_aliases.hpp>
#include <abc/brand_config.hpp>
#include <abc/config.hpp>
#include <abc/i18n.hpp>
#include <abc/launcher/manual_map.hpp>
#include <abc/launcher/release_update.hpp>
#include <abc/liquid_glass.hpp>
#include <abc/menu_keys.hpp>
#include <abc/path_utf8.hpp>
#include <abc/platform_notice.hpp>
#include <abc/platform_ui_layout.hpp>
#include <abc/platform_ui_theme.hpp>
#include <abc/runtime_launch.hpp>
#include <abc/safe_zip.hpp>
#include <abc/telemetry.hpp>
#include <abc/ui_config.hpp>
#include <abc/ui_resource_decoder.hpp>
#include <abc/ui_theme_config.hpp>

#include <Windows.h>
#include <d3d11.h>
#include <dxgi1_2.h>
#include <shellapi.h>
#include <shobjidl.h>
#include <winhttp.h>
#include <wrl/client.h>

#include <backends/imgui_impl_dx11.h>
#include <backends/imgui_impl_win32.h>
#include <imgui.h>
#include <imgui_internal.h>

#include <algorithm>
#include <array>
#include <atomic>
#include <chrono>
#include <cmath>
#include <condition_variable>
#include <cstdio>
#include <cstdint>
#include <deque>
#include <filesystem>
#include <fstream>
#include <functional>
#include <initializer_list>
#include <memory>
#include <mutex>
#include <optional>
#include <span>
#include <stop_token>
#include <string>
#include <string_view>
#include <system_error>
#include <thread>
#include <utility>
#include <vector>

extern IMGUI_IMPL_API LRESULT ImGui_ImplWin32_WndProcHandler(
    HWND window, UINT message, WPARAM wparam, LPARAM lparam);

ABC_NAMESPACE_BEGIN
namespace launcher_ui {
namespace {

using Microsoft::WRL::ComPtr;

#define ABC_LAUNCHER_UI_STR_INNER(x) #x
#define ABC_LAUNCHER_UI_STR(x) ABC_LAUNCHER_UI_STR_INNER(x)

constexpr float kCaptionHeight = 64.0f;
constexpr float kLauncherCanvasWidth = 1280.0f;
constexpr float kLauncherCanvasHeight = 860.0f;
constexpr float kLauncherBandTop = 69.3f;
constexpr float kModeHeight = 76.0f;
constexpr float kLaunchActionRowBottom = 82.0f;
constexpr float kLaunchActionRowHeight = 62.0f;
constexpr float kLauncherBaseFontPixels = 13.0f;
constexpr float kLauncherFontScale = 20.0f / kLauncherBaseFontPixels;
constexpr std::array<float, 1> kLauncherFontScales{2.00f};
constexpr std::array<char32_t, 8> kLauncherIcons{
    0xe838, 0xe72c, 0xe768, 0xe73e, 0xe7ba, 0xe711, 0xe8b7, 0xe8e5};
constexpr float kDefaultDpi = 96.0f;
const ImVec4 kLauncherMutedInkLightSurface(0.24f, 0.21f, 0.15f, 1.0f);

enum class MessageKind : std::uint8_t { Neutral, Success, Error };
enum class ProcessAnnounce : std::uint8_t { Always, Never, OnChange };

// Optional MessageId helpers so abc_launcher_ui compiles cleanly against every
// downstream product catalog without requiring product-specific enum entries.
template <class FallbackFn>
const char* OptionalText(const Translator& translator, FallbackFn&& fallback) noexcept {
    return fallback(translator);
}

const char* TextOrFallback(const Translator& translator, bool is_zh,
    const char* zh_fallback, const char* en_fallback) noexcept {
    static_cast<void>(translator);
    return is_zh ? zh_fallback : en_fallback;
}

bool IsChineseLocale(const Translator& translator) noexcept {
    return translator.locale() == Locale::ZhCn
#if ABC_I18N_ENABLE_ZH_TW
        || translator.locale() == Locale::ZhTw
#endif
        ;
}

template <class Enum = MessageId>
const char* AppearanceSectionText(const Translator& t) noexcept {
    if constexpr (requires { Enum::LauncherSectionAppearance; }) {
        return t.Text(Enum::LauncherSectionAppearance).data();
    } else if constexpr (requires { Enum::LauncherAppearance; }) {
        return t.Text(Enum::LauncherAppearance).data();
    } else {
        return TextOrFallback(t, IsChineseLocale(t), "外观", "Appearance");
    }
}

template <class Enum = MessageId>
const char* InjectRunningActionText(const Translator& t) noexcept {
    if constexpr (requires { Enum::LauncherActionInjectRunning; }) {
        return t.Text(Enum::LauncherActionInjectRunning).data();
    } else {
        return TextOrFallback(t, IsChineseLocale(t), "注入到运行中的进程", "Inject into Running");
    }
}

template <class Enum = MessageId>
const char* CloseAfterAttachText(const Translator& t) noexcept {
    if constexpr (requires { Enum::LauncherSettingCloseAfterAttach; }) {
        return t.Text(Enum::LauncherSettingCloseAfterAttach).data();
    } else {
        return TextOrFallback(t, IsChineseLocale(t), "附加成功后自动关闭启动器", "Close launcher after attaching");
    }
}

template <class Enum = MessageId>
constexpr MessageId SettingsSavedMessageId() noexcept {
    if constexpr (requires { Enum::LauncherStatusSettingsSaved; }) {
        return Enum::LauncherStatusSettingsSaved;
    } else {
        return Enum::SettingsSaved;
    }
}

template <class Enum = MessageId>
constexpr MessageId InjectingStatusMessageId() noexcept {
    if constexpr (requires { Enum::LauncherStatusInjectingProcess; }) {
        return Enum::LauncherStatusInjectingProcess;
    } else {
        return Enum::LauncherStatusLaunchingAttach;
    }
}

template <class Enum = MessageId>
constexpr MessageId InjectedStatusMessageId() noexcept {
    if constexpr (requires { Enum::LauncherStatusInjected; }) {
        return Enum::LauncherStatusInjected;
    } else {
        return Enum::LauncherStatusLaunchAttached;
    }
}

template <class Enum = MessageId>
constexpr MessageId InjectFailedStatusMessageId() noexcept {
    if constexpr (requires { Enum::LauncherStatusInjectFailed; }) {
        return Enum::LauncherStatusInjectFailed;
    } else {
        return Enum::LauncherStatusLaunchAttachFailed;
    }
}

template <class Enum = MessageId>
const char* ThemeSettingText(const Translator& t) noexcept {
    if constexpr (requires { Enum::LauncherSettingTheme; }) {
        return t.Text(Enum::LauncherSettingTheme).data();
    } else {
        return t.Text(Enum::SettingsPalette).data();
    }
}

template <class Enum = MessageId>
const char* LanguageSettingText(const Translator& t) noexcept {
    if constexpr (requires { Enum::LauncherSettingLanguage; }) {
        return t.Text(Enum::LauncherSettingLanguage).data();
    } else {
        return t.Text(Enum::SettingsLanguage).data();
    }
}

template <class Enum = MessageId>
const char* SkipOfficialLauncherText(const Translator& t, const LauncherAppSpec& spec) noexcept {
    if (!spec.skip_official_launcher_label.empty()) return spec.skip_official_launcher_label.c_str();
    if constexpr (requires { Enum::LauncherSettingSkipOfficialLauncher; }) {
        return t.Text(Enum::LauncherSettingSkipOfficialLauncher).data();
    } else {
        return "Skip official launcher";
    }
}

template <class Enum = MessageId>
const char* CompatibilityModeText(const Translator& t, const LauncherAppSpec& spec) noexcept {
    if (!spec.compatibility_mode_label.empty()) return spec.compatibility_mode_label.c_str();
    if constexpr (requires { Enum::LauncherSettingCompatibilityMode; }) {
        return t.Text(Enum::LauncherSettingCompatibilityMode).data();
    } else {
        return "Compatibility injection mode";
    }
}

template <class Enum = MessageId>
const char* PrimaryLaunchModeText(const Translator& t, const LauncherAppSpec& spec) noexcept {
    if (!spec.primary_launch_mode_label.empty()) return spec.primary_launch_mode_label.c_str();
    if constexpr (requires { Enum::LauncherModeLiveAttach; }) {
        return t.Text(Enum::LauncherModeLiveAttach).data();
    } else {
        return "Inject Mode";
    }
}

template <class Enum = MessageId>
const char* OpenOfficialLauncherText(const Translator& t, const LauncherAppSpec& spec) noexcept {
    if (!spec.open_official_launcher_label.empty()) return spec.open_official_launcher_label.c_str();
    if constexpr (requires { Enum::LauncherOpenJapaneseLauncher; }) {
        return t.Text(Enum::LauncherOpenJapaneseLauncher).data();
    } else {
        return "Open Official Launcher";
    }
}

const char* OfficialLauncherDirText(const Translator& t) noexcept {
    return TextOrFallback(t, IsChineseLocale(t), "启动器目录", "Launcher Directory");
}

const char* ChooseOfficialLauncherText(const Translator& t) noexcept {
    return TextOrFallback(t, IsChineseLocale(t), "选择启动器可执行文件", "Select launcher executable");
}

ImVec4 ThemeColor(const PlatformUiColor& color) noexcept {
    return {color.red, color.green, color.blue, color.alpha};
}

std::filesystem::path ExecutablePath() {
    std::wstring path(32768, L'\0');
    const DWORD length = GetModuleFileNameW(nullptr, path.data(), static_cast<DWORD>(path.size()));
    if (length == 0 || length >= path.size()) return {};
    path.resize(length);
    return std::filesystem::path(path);
}

std::filesystem::path ExecutableDirectory() {
    return ExecutablePath().parent_path();
}

struct AdministratorLaunchResult final {
    bool run_current_process{};
    int exit_code{};
};

AdministratorLaunchResult EnsureAdministrator(PWSTR command_line) noexcept {
    HANDLE token{};
    if (OpenProcessToken(GetCurrentProcess(), TOKEN_QUERY, &token) == FALSE) {
        return {false, static_cast<int>(GetLastError())};
    }
    TOKEN_ELEVATION elevation{};
    DWORD returned{};
    const BOOL queried = GetTokenInformation(
        token, TokenElevation, &elevation, sizeof(elevation), &returned);
    const DWORD query_error = queried == FALSE ? GetLastError() : ERROR_SUCCESS;
    CloseHandle(token);
    if (queried == FALSE) return {false, static_cast<int>(query_error)};
    if (elevation.TokenIsElevated != 0) return {true, ERROR_SUCCESS};

    const auto executable = ExecutablePath();
    if (executable.empty()) return {false, ERROR_FILE_NOT_FOUND};
    const std::wstring working_directory = executable.parent_path().wstring();
    SHELLEXECUTEINFOW launch{
        .cbSize = sizeof(launch),
        .fMask = SEE_MASK_NOCLOSEPROCESS | SEE_MASK_NOASYNC,
        .lpVerb = L"runas",
        .lpFile = executable.c_str(),
        .lpParameters = command_line != nullptr && command_line[0] != L'\0'
            ? command_line : nullptr,
        .lpDirectory = working_directory.c_str(),
        .nShow = SW_SHOWNORMAL,
    };
    if (ShellExecuteExW(&launch) == FALSE) {
        return {false, static_cast<int>(GetLastError())};
    }
    if (launch.hProcess != nullptr) CloseHandle(launch.hProcess);
    return {false, ERROR_SUCCESS};
}

HMODULE LoadSystemDwmapi() {
    std::wstring directory(32768, L'\0');
    const UINT length = GetSystemDirectoryW(
        directory.data(), static_cast<UINT>(directory.size()));
    if (length == 0 || length >= directory.size()) return nullptr;
    directory.resize(length);
    return LoadLibraryExW(
        (std::filesystem::path(directory) / L"dwmapi.dll").c_str(),
        nullptr, LOAD_LIBRARY_SEARCH_SYSTEM32);
}

std::string WideUtf8(std::wstring_view value) {
    if (value.empty()) return {};
    const int size = WideCharToMultiByte(
        CP_UTF8, WC_ERR_INVALID_CHARS, value.data(), static_cast<int>(value.size()),
        nullptr, 0, nullptr, nullptr);
    if (size <= 0) return {};
    std::string result(static_cast<std::size_t>(size), '\0');
    if (WideCharToMultiByte(
            CP_UTF8, WC_ERR_INVALID_CHARS, value.data(), static_cast<int>(value.size()),
            result.data(), size, nullptr, nullptr) != size) {
        return {};
    }
    return result;
}

std::wstring Utf8Wide(std::string_view value) {
    if (value.empty()) return {};
    const int size = MultiByteToWideChar(
        CP_UTF8, MB_ERR_INVALID_CHARS, value.data(), static_cast<int>(value.size()),
        nullptr, 0);
    if (size <= 0) return {};
    std::wstring result(static_cast<std::size_t>(size), L'\0');
    if (MultiByteToWideChar(
            CP_UTF8, MB_ERR_INVALID_CHARS, value.data(), static_cast<int>(value.size()),
            result.data(), size) != size) {
        return {};
    }
    return result;
}

std::string PathUtf8(const std::filesystem::path& path) {
    auto native = path;
    native.make_preferred();
    return WideUtf8(native.native());
}

std::string VirtualKeyName(const std::uint32_t key) {
    if (auto resolved = ResolveVirtualKeyNameUtf8(key)) {
        return std::move(*resolved);
    }
    return "Key " + std::to_string(key);
}

bool PathsEqual(
    const std::filesystem::path& left, const std::filesystem::path& right) noexcept {
    try {
        const std::wstring left_value = left.lexically_normal().wstring();
        const std::wstring right_value = right.lexically_normal().wstring();
        return !left_value.empty() && !right_value.empty() &&
            CompareStringOrdinal(
                left_value.c_str(), -1, right_value.c_str(), -1, TRUE) == CSTR_EQUAL;
    } catch (...) {
        return false;
    }
}

std::string EncodeUtf8(char32_t codepoint) {
    std::string result;
    if (codepoint <= 0x7fU) {
        result.push_back(static_cast<char>(codepoint));
    } else if (codepoint <= 0x7ffU) {
        result.push_back(static_cast<char>(0xc0U | (codepoint >> 6U)));
        result.push_back(static_cast<char>(0x80U | (codepoint & 0x3fU)));
    } else {
        result.push_back(static_cast<char>(0xe0U | (codepoint >> 12U)));
        result.push_back(static_cast<char>(0x80U | ((codepoint >> 6U) & 0x3fU)));
        result.push_back(static_cast<char>(0x80U | (codepoint & 0x3fU)));
    }
    return result;
}

std::string Ellipsize(std::string_view value, float width) {
    if (ImGui::CalcTextSize(value.data(), value.data() + value.size()).x <= width) {
        return std::string(value);
    }
    constexpr std::string_view suffix{"..."};
    if (ImGui::CalcTextSize(suffix.data(), suffix.data() + suffix.size()).x > width) {
        return {};
    }
    std::size_t end = value.size();
    while (end > 0) {
        --end;
        while (end > 0 && (static_cast<unsigned char>(value[end]) & 0xc0U) == 0x80U) {
            --end;
        }
        const auto candidate = std::string(value.substr(0, end)) + std::string(suffix);
        if (ImGui::CalcTextSize(candidate.c_str()).x <= width) return candidate;
    }
    return std::string(suffix);
}

const char* Glyph(char32_t codepoint) {
    struct Entry final { char32_t codepoint; std::string text; };
    static const std::array<Entry, kLauncherIcons.size()> entries = [] {
        std::array<Entry, kLauncherIcons.size()> result{};
        for (std::size_t index = 0; index < kLauncherIcons.size(); ++index) {
            result[index] = {kLauncherIcons[index], EncodeUtf8(kLauncherIcons[index])};
        }
        return result;
    }();
    const auto found = std::find_if(entries.begin(), entries.end(), [codepoint](const auto& entry) {
        return entry.codepoint == codepoint;
    });
    return found == entries.end() ? "?" : found->text.c_str();
}

struct LauncherMessage final {
    std::optional<MessageId> id;
    std::vector<std::string> arguments;
    std::string literal;
    std::string detail;
    friend bool operator==(const LauncherMessage&, const LauncherMessage&) = default;
};

LauncherMessage MakeMessage(
    MessageId id, std::initializer_list<std::string_view> args = {}, std::string detail = {}) {
    LauncherMessage m;
    m.id = id;
    m.arguments.reserve(args.size());
    for (const auto a : args) m.arguments.emplace_back(a);
    m.detail = std::move(detail);
    return m;
}

LauncherMessage MakeLiteralMessage(std::string literal, std::string detail = {}) {
    LauncherMessage m;
    m.literal = std::move(literal);
    m.detail = std::move(detail);
    return m;
}

struct LauncherTheme final {
    std::uint64_t revision{};
    PlatformUiLayoutDocument layout;
    mutable UiRgba8Image background;
    mutable std::vector<UiRgba8Image> stickers;

    [[nodiscard]] bool HasBackground() const noexcept {
        return background.width != 0 && background.height != 0 &&
            layout.background.mode != PlatformUiBackgroundMode::Disabled;
    }
};

std::shared_ptr<const LauncherTheme> LoadLauncherTheme(
    const std::filesystem::path& runtime_root,
    const LauncherConfig& configuration, const std::uint64_t revision) {
    auto prepared = PreparePlatformUiLayout(
        runtime_root, ResolveLauncherUiLayoutFile(runtime_root, configuration.theme), revision);
    auto result = std::make_shared<LauncherTheme>();
    result->revision = revision;
    result->layout = std::move(prepared.layout);
    result->background = std::move(prepared.background);
    result->stickers = std::move(prepared.stickers);
    const auto original_path = result->layout.background.path;
    if (!configuration.artwork.background.empty()) {
        result->layout.background.path = configuration.artwork.background;
        if (result->layout.background.mode == PlatformUiBackgroundMode::Disabled &&
            configuration.artwork.background_mode < 0) {
            result->layout.background.mode = PlatformUiBackgroundMode::Crop;
        }
        if (result->layout.background.opacity <= 0.0f) result->layout.background.opacity = 1.0f;
    }
    if (configuration.artwork.background_mode >= 0) {
        result->layout.background.mode =
            static_cast<PlatformUiBackgroundMode>(configuration.artwork.background_mode);
    }
    if (configuration.artwork.surface_opacity >= 0.0f) {
        result->layout.surface_opacity = configuration.artwork.surface_opacity;
    }
    if (result->layout.background.mode == PlatformUiBackgroundMode::Disabled) {
        result->background = {};
    } else if (original_path != result->layout.background.path || result->background.width == 0) {
        result->background = {};
        std::filesystem::path resolved;
        if (ResolvePlatformUiLayoutPath(runtime_root, result->layout.background.path, resolved)) {
            const auto bytes = ReadUiResourceBytes(resolved, kDefaultUiResourceEncodedByteLimit);
            if (bytes) {
                auto decoded = DecodeUiImageRgba8(bytes.bytes);
                if (decoded) result->background = std::move(decoded.image);
            }
        }
    }
    return result;
}

enum class LauncherUpdatePhase : std::uint8_t {
    Idle, Checking, UpToDate, Available, Downloading, Installing, Installed, Failed,
};

enum class LauncherUpdateFailure : std::uint8_t {
    None, Network, RateLimited, Http, NotRelease, Check, Install,
};

struct LauncherUpdateStatus final {
    LauncherUpdatePhase phase{LauncherUpdatePhase::Idle};
    bool auto_check{true};
    std::string skipped_version;
    std::string remote_tag;
    std::string remote_version;
    std::string page_url;
    launcher::ReleaseAsset asset;
    std::string notes;
    std::vector<LauncherExternalLink> extra_links;
    LauncherUpdateFailure failure{LauncherUpdateFailure::None};
    int http_status{};
    std::string detail;

    [[nodiscard]] bool Busy() const noexcept {
        return phase == LauncherUpdatePhase::Checking ||
            phase == LauncherUpdatePhase::Downloading ||
            phase == LauncherUpdatePhase::Installing;
    }

    [[nodiscard]] bool CanInstall() const noexcept {
        return !asset.download_url.empty() &&
            (phase == LauncherUpdatePhase::Available ||
             (phase == LauncherUpdatePhase::Failed && failure == LauncherUpdateFailure::Install));
    }
};

struct LauncherDownloadProgress final {
    std::atomic<long long> bytes{};
    std::atomic<long long> total{};
    std::atomic<bool> cancel{};
    std::mutex handle_mutex;
    HINTERNET active_session{};

    void SetActiveSession(HINTERNET session) noexcept {
        std::scoped_lock lock(handle_mutex);
        active_session = session;
    }

    void Cancel() noexcept {
        cancel.store(true);
        HINTERNET session{};
        {
            std::scoped_lock lock(handle_mutex);
            session = std::exchange(active_session, nullptr);
        }
        if (session != nullptr) WinHttpCloseHandle(session);
    }
};

LauncherDownloadProgress g_update_download;

constexpr long long kMaximumUpdateDownloadBytes = 256LL * 1024LL * 1024LL;

bool IsSafeHttpsUrl(std::string_view url) noexcept {
    if (url.empty() || url.size() > 2048U) return false;
    for (const unsigned char ch : url) {
        if (ch < 0x20U || ch == 0x7FU) return false;
    }
    const std::wstring wide = Utf8Wide(url);
    if (wide.empty()) return false;
    URL_COMPONENTSW parts{sizeof(parts)};
    wchar_t host[256]{};
    parts.lpszHostName = host;
    parts.dwHostNameLength = static_cast<DWORD>(std::size(host));
    if (!WinHttpCrackUrl(wide.c_str(), 0, 0, &parts)) return false;
    return parts.nScheme == INTERNET_SCHEME_HTTPS && parts.dwHostNameLength > 0;
}

void OpenExternalUrl(std::string_view url) noexcept {
    if (!IsSafeHttpsUrl(url)) return;
    const std::wstring wide = Utf8Wide(url);
    if (wide.empty()) return;
    ShellExecuteW(nullptr, L"open", wide.c_str(), nullptr, nullptr, SW_SHOWNORMAL);
}

std::string HttpGetUrl(
    const std::string& url, int* status_code, DWORD timeout_ms = 8000,
    std::stop_token stop = {}) {
    if (status_code != nullptr) *status_code = 0;
    if (stop.stop_requested() || !IsSafeHttpsUrl(url)) return {};
    const std::wstring wide_url = Utf8Wide(url);
    if (wide_url.empty()) return {};
    URL_COMPONENTSW parts{sizeof(parts)};
    wchar_t host[256]{};
    wchar_t path[2048]{};
    parts.lpszHostName = host;
    parts.dwHostNameLength = static_cast<DWORD>(std::size(host));
    parts.lpszUrlPath = path;
    parts.dwUrlPathLength = static_cast<DWORD>(std::size(path));
    if (!WinHttpCrackUrl(wide_url.c_str(), 0, 0, &parts) ||
        parts.nScheme != INTERNET_SCHEME_HTTPS) {
        return {};
    }

    HINTERNET session = WinHttpOpen(
        (Utf8Wide(ABC_BRAND_PASCAL) + L"Launcher/1.0").c_str(),
        WINHTTP_ACCESS_TYPE_AUTOMATIC_PROXY, WINHTTP_NO_PROXY_NAME, WINHTTP_NO_PROXY_BYPASS, 0);
    if (session == nullptr) return {};
    WinHttpSetTimeouts(session, static_cast<int>(timeout_ms), static_cast<int>(timeout_ms),
        static_cast<int>(timeout_ms), static_cast<int>(timeout_ms));

    std::mutex session_mutex;
    HINTERNET owned_session = session;
    const auto close_session = [&]() noexcept {
        HINTERNET handle{};
        {
            std::scoped_lock lock(session_mutex);
            handle = std::exchange(owned_session, nullptr);
        }
        if (handle != nullptr) WinHttpCloseHandle(handle);
    };
    std::stop_callback on_stop(stop, close_session);

    std::string body;
    if (!stop.stop_requested()) {
        if (HINTERNET conn = WinHttpConnect(session, host, parts.nPort, 0)) {
            if (HINTERNET req = WinHttpOpenRequest(
                    conn, L"GET", path, nullptr, WINHTTP_NO_REFERER,
                    WINHTTP_DEFAULT_ACCEPT_TYPES, WINHTTP_FLAG_SECURE)) {
                const wchar_t* headers = L"Accept: application/vnd.github+json\r\n";
                if (WinHttpSendRequest(req, headers, static_cast<DWORD>(-1), nullptr, 0, 0, 0) &&
                    WinHttpReceiveResponse(req, nullptr)) {
                    DWORD code{};
                    DWORD code_size = sizeof(code);
                    if (WinHttpQueryHeaders(req, WINHTTP_QUERY_STATUS_CODE | WINHTTP_QUERY_FLAG_NUMBER,
                            WINHTTP_HEADER_NAME_BY_INDEX, &code, &code_size, WINHTTP_NO_HEADER_INDEX)) {
                        if (status_code != nullptr) *status_code = static_cast<int>(code);
                    }
                    std::array<char, 8192> buf{};
                    DWORD read{};
                    while (!stop.stop_requested() &&
                           WinHttpReadData(req, buf.data(), static_cast<DWORD>(buf.size()), &read) &&
                           read > 0) {
                        if (body.size() + read > 2U * 1024U * 1024U) break;
                        body.append(buf.data(), read);
                    }
                }
                WinHttpCloseHandle(req);
            }
            WinHttpCloseHandle(conn);
        }
    }
    close_session();
    return stop.stop_requested() ? std::string{} : body;
}

bool DownloadUrlToFile(const std::string& url, const std::filesystem::path& destination,
    LauncherDownloadProgress* progress) {
    if (progress != nullptr) {
        progress->bytes.store(0);
        progress->total.store(0);
        progress->cancel.store(false);
    }
    if (!IsSafeHttpsUrl(url)) return false;
    const std::wstring wide_url = Utf8Wide(url);
    if (wide_url.empty()) return false;
    URL_COMPONENTSW parts{sizeof(parts)};
    wchar_t host[256]{};
    wchar_t path[2048]{};
    parts.lpszHostName = host;
    parts.dwHostNameLength = static_cast<DWORD>(std::size(host));
    parts.lpszUrlPath = path;
    parts.dwUrlPathLength = static_cast<DWORD>(std::size(path));
    if (!WinHttpCrackUrl(wide_url.c_str(), 0, 0, &parts) ||
        parts.nScheme != INTERNET_SCHEME_HTTPS) {
        return false;
    }

    HINTERNET session = WinHttpOpen(
        (Utf8Wide(ABC_BRAND_PASCAL) + L"Launcher/1.0").c_str(),
        WINHTTP_ACCESS_TYPE_AUTOMATIC_PROXY, WINHTTP_NO_PROXY_NAME, WINHTTP_NO_PROXY_BYPASS, 0);
    if (session == nullptr) return false;
    WinHttpSetTimeouts(session, 15000, 15000, 30000, 30000);
    if (progress != nullptr) progress->SetActiveSession(session);

    bool ok = false;
    if (HINTERNET conn = WinHttpConnect(session, host, parts.nPort, 0)) {
        if (HINTERNET req = WinHttpOpenRequest(
                conn, L"GET", path, nullptr, WINHTTP_NO_REFERER,
                WINHTTP_DEFAULT_ACCEPT_TYPES, WINHTTP_FLAG_SECURE)) {
            if (WinHttpSendRequest(req, WINHTTP_NO_ADDITIONAL_HEADERS, 0, nullptr, 0, 0, 0) &&
                WinHttpReceiveResponse(req, nullptr)) {
                DWORD code{};
                DWORD code_size = sizeof(code);
                WinHttpQueryHeaders(req, WINHTTP_QUERY_STATUS_CODE | WINHTTP_QUERY_FLAG_NUMBER,
                    WINHTTP_HEADER_NAME_BY_INDEX, &code, &code_size, WINHTTP_NO_HEADER_INDEX);
                wchar_t len_text[64]{};
                DWORD len_size = sizeof(len_text);
                long long declared_length = 0;
                if (WinHttpQueryHeaders(req, WINHTTP_QUERY_CONTENT_LENGTH,
                        WINHTTP_HEADER_NAME_BY_INDEX, len_text, &len_size, WINHTTP_NO_HEADER_INDEX)) {
                    declared_length = _wcstoi64(len_text, nullptr, 10);
                    if (progress != nullptr && declared_length > 0) progress->total.store(declared_length);
                }
                if (code == 200 && declared_length <= kMaximumUpdateDownloadBytes) {
                    std::ofstream out(destination, std::ios::binary | std::ios::trunc);
                    std::array<char, 32768> buf{};
                    DWORD read{};
                    long long total_written = 0;
                    ok = static_cast<bool>(out);
                    while (ok && WinHttpReadData(req, buf.data(), static_cast<DWORD>(buf.size()), &read) && read > 0) {
                        if (total_written + static_cast<long long>(read) > kMaximumUpdateDownloadBytes) {
                            ok = false;
                            break;
                        }
                        out.write(buf.data(), read);
                        total_written += read;
                        if (progress != nullptr) {
                            progress->bytes.store(total_written);
                            if (progress->cancel.load()) {
                                ok = false;
                                break;
                            }
                        }
                    }
                    out.close();
                    if (!out || total_written == 0) ok = false;
                }
            }
            WinHttpCloseHandle(req);
        }
        WinHttpCloseHandle(conn);
    }
    if (progress != nullptr) {
        HINTERNET handle{};
        {
            std::scoped_lock lock(progress->handle_mutex);
            handle = std::exchange(progress->active_session, nullptr);
        }
        if (handle != nullptr) WinHttpCloseHandle(handle);
    } else {
        WinHttpCloseHandle(session);
    }
    if (!ok) {
        std::error_code ec;
        std::filesystem::remove(destination, ec);
    }
    return ok;
}

struct LauncherSnapshot final {
    std::string selected_client{"default"};
    bool skip_official_launcher{true};
    bool close_after_attach{false};
    bool compatibility_mode{false};
    bool close_pending{};
    bool launcher_executable_approved{};
    std::filesystem::path game_directory;
    std::filesystem::path launcher_executable;
    std::vector<launcher::AttachableProcess> processes;
    DWORD attached_process{};
    bool core_available{};
    bool restart_pending{};
    LauncherUpdateStatus update;
    std::string runtime_version;
    std::string runtime_message;
    std::uint32_t toggle_key{VK_INSERT};
    std::string theme{"paper"};
    std::string language{"auto"};
    LauncherThemeArtwork artwork;
    PlatformUiCustomColors custom_colors;
    int frame_rate_limit{kLauncherDefaultFrameRate};
    std::shared_ptr<const Translator> translator;
    std::shared_ptr<const LauncherTheme> theme_layout;
    std::string settings_error;
    bool busy{};
    LauncherMessage message;
    MessageKind message_kind{MessageKind::Neutral};
};

class LauncherController final {
public:
    LauncherController(
        std::filesystem::path payload_root,
        std::filesystem::path runtime_directory,
        std::filesystem::path ini_path,
        const LauncherAppSpec& spec,
        const LauncherConfig& initial_config,
        std::shared_ptr<const Translator> initial_translator)
        : payload_root_(std::move(payload_root)),
          runtime_directory_(std::move(runtime_directory)),
          ini_path_(std::move(ini_path)),
          configuration_path_(DefaultLauncherConfigPath(payload_root_)),
          spec_(spec),
          configuration_(initial_config),
          state_{
              .selected_client = initial_config.selected_client,
              .skip_official_launcher = initial_config.skip_official_launcher,
              .close_after_attach = initial_config.close_after_attach,
              .compatibility_mode = initial_config.compatibility_mode,
              .launcher_executable_approved = initial_config.FindClient(initial_config.selected_client)
                  ? initial_config.FindClient(initial_config.selected_client)->launcher_executable_approved
                  : false,
              .game_directory = initial_config.FindClient(initial_config.selected_client)
                  ? initial_config.FindClient(initial_config.selected_client)->game_directory
                  : std::filesystem::path{},
              .launcher_executable = initial_config.FindClient(initial_config.selected_client)
                  ? initial_config.FindClient(initial_config.selected_client)->launcher_executable
                  : std::filesystem::path{},
              .update = {
                  .auto_check = initial_config.update.auto_check,
                  .skipped_version = initial_config.update.skipped_version,
              },
              .theme = initial_config.theme,
              .language = initial_config.language,
              .artwork = initial_config.artwork,
              .custom_colors = initial_config.custom_colors,
              .frame_rate_limit = initial_config.frame_rate_limit,
              .translator = std::move(initial_translator)},
          worker_([this](std::stop_token stop) { WorkerMain(stop); }) {
        Queue(MessageId::LauncherStatusScanningLocal, [this] { InitializePathsImpl(); });
    }

    ~LauncherController() {
        g_update_download.Cancel();
        update_check_worker_.request_stop();
        if (update_check_worker_.joinable()) update_check_worker_.join();
        worker_.request_stop();
        queue_changed_.notify_all();
        if (worker_.joinable()) worker_.join();
        if (state_.theme_layout != nullptr) static_cast<void>(PersistConfigurationImpl());
    }

    LauncherController(const LauncherController&) = delete;
    LauncherController& operator=(const LauncherController&) = delete;

    [[nodiscard]] LauncherSnapshot Snapshot() const {
        std::scoped_lock lock(state_mutex_);
        return state_;
    }

    void AttachWindow(HWND window) noexcept { window_.store(window, std::memory_order_release); }

    const LauncherClientSpec& ActiveClientSpec(std::string_view key) const {
        for (const auto& c : spec_.clients) {
            if (c.key == key) return c;
        }
        return spec_.clients.front();
    }

    void SelectClient(std::string key) {
        {
            std::scoped_lock lock(state_mutex_);
            if (state_.busy || configuration_.selected_client == key) return;
            configuration_.selected_client = key;
            const auto& paths = configuration_.ForClient(key);
            state_.selected_client = key;
            state_.game_directory = paths.game_directory;
            state_.launcher_executable = paths.launcher_executable;
            state_.launcher_executable_approved = paths.launcher_executable_approved;
            state_.processes.clear();
            state_.attached_process = 0;
        }
        Queue(MessageId::LauncherStatusScanningLocal, [this, key = std::move(key)] {
            ReconcileClientPathsImpl(key);
            static_cast<void>(PersistConfigurationImpl());
            RefreshProcessesImpl();
        });
    }

    void SelectGameDirectory(std::filesystem::path directory) {
        std::string key;
        {
            std::scoped_lock lock(state_mutex_);
            if (state_.busy) return;
            key = state_.selected_client;
            state_.game_directory = std::move(directory);
            configuration_.ForClient(key).game_directory = state_.game_directory;
        }
        Queue(MessageId::LauncherStatusScanningLocal, [this] {
            const auto saved = PersistConfigurationImpl();
            RefreshProcessesImpl(ProcessAnnounce::Never);
            if (!saved.Ok()) PublishMessage(MessageId::LauncherStatusUnexpectedFailure, MessageKind::Error, saved.message);
        });
    }

    void SelectLauncherExecutable(std::filesystem::path executable) {
        std::string key;
        {
            std::scoped_lock lock(state_mutex_);
            if (state_.busy) return;
            key = state_.selected_client;
            const auto& client = ActiveClientSpec(key);
            state_.launcher_executable = std::move(executable);
            state_.launcher_executable_approved = client.require_launcher_approval;
            auto& paths = configuration_.ForClient(key);
            paths.launcher_executable = state_.launcher_executable;
            paths.launcher_executable_approved = state_.launcher_executable_approved;
        }
        Queue(MessageId::LauncherStatusScanningLocal, [this] {
            const auto saved = PersistConfigurationImpl();
            RefreshProcessesImpl();
            if (!saved.Ok()) PublishMessage(MessageId::LauncherStatusUnexpectedFailure, MessageKind::Error, saved.message);
        });
    }

    void OpenOfficialLauncher() {
        Queue(MessageId::LauncherStatusScanningLocal, [this] {
            const auto snapshot = Snapshot();
            const auto& client = ActiveClientSpec(snapshot.selected_client);
            std::filesystem::path launcher;
            if (!client.require_launcher_approval || snapshot.launcher_executable_approved) {
                launcher = snapshot.launcher_executable;
            }
            const auto opened = launcher.empty() ? static_cast<INT_PTR>(SE_ERR_FNF)
                : reinterpret_cast<INT_PTR>(ShellExecuteW(nullptr, L"open", launcher.c_str(),
                    nullptr, launcher.parent_path().c_str(), SW_SHOWNORMAL));
            std::scoped_lock lock(state_mutex_);
            if (opened > 32) {
                state_.message = MakeMessage(MessageId::LauncherStatusLaunchAttached, {"0"});
                state_.message_kind = MessageKind::Success;
                if (configuration_.close_after_attach) state_.close_pending = true;
            } else {
                state_.message = MakeMessage(MessageId::LauncherStatusLaunchAttachFailed,
                    {std::to_string(static_cast<DWORD>(opened))});
                state_.message_kind = MessageKind::Error;
            }
        });
    }

    void RefreshProcesses() {
        Queue(MessageId::LauncherStatusScanningProcesses, [this] { RefreshProcessesImpl(); });
    }

    void PollProcesses() {
        constexpr auto interval = std::chrono::seconds(2);
        std::string client_key;
        {
            std::scoped_lock lock(state_mutex_);
            if (state_.busy) return;
            client_key = state_.selected_client;
            const auto now = std::chrono::steady_clock::now();
            if (last_process_poll_ != std::chrono::steady_clock::time_point{} &&
                now - last_process_poll_ < interval) {
                return;
            }
            last_process_poll_ = now;
        }
        {
            std::scoped_lock lock(queue_mutex_);
            queue_.push_back({[this, client_key] {
                RefreshProcessesImpl(ProcessAnnounce::OnChange, client_key);
            }, false});
        }
        queue_changed_.notify_one();
    }

    void SetSkipOfficialLauncher(bool enabled) {
        std::scoped_lock lock(state_mutex_);
        configuration_.skip_official_launcher = enabled;
        state_.skip_official_launcher = enabled;
        settings_dirty_ = true;
    }

    void SetCloseAfterAttach(bool enabled) {
        std::scoped_lock lock(state_mutex_);
        configuration_.close_after_attach = enabled;
        state_.close_after_attach = enabled;
        settings_dirty_ = true;
    }

    void SetCompatibilityMode(bool enabled) {
        std::scoped_lock lock(state_mutex_);
        configuration_.compatibility_mode = enabled;
        state_.compatibility_mode = enabled;
        settings_dirty_ = true;
    }

    void SetAutoCheckUpdates(bool enabled) {
        std::scoped_lock lock(state_mutex_);
        configuration_.update.auto_check = enabled;
        state_.update.auto_check = enabled;
        settings_dirty_ = true;
    }

    void SkipUpdateVersion(std::string version) {
        std::scoped_lock lock(state_mutex_);
        configuration_.update.skipped_version = version;
        state_.update.skipped_version = std::move(version);
        settings_dirty_ = true;
    }

    void SetTheme(std::string theme) {
        {
            std::scoped_lock lock(state_mutex_);
            if (state_.busy || configuration_.theme == theme) return;
            configuration_.theme = theme;
            state_.theme = theme;
            state_.settings_error.clear();
        }
        Queue(MessageId::LauncherStatusSavingSettings, [this] {
            LauncherConfig copy;
            {
                std::scoped_lock lock(state_mutex_);
                copy = configuration_;
            }
            auto loaded = LoadLauncherTheme(runtime_directory_, copy, ++theme_revision_);
            const auto saved = PersistConfigurationImpl();
            std::scoped_lock lock(state_mutex_);
            state_.theme_layout = std::move(loaded);
            if (!saved.Ok()) state_.settings_error = saved.message;
        });
    }

    void SetCustomColors(const PlatformUiCustomColors& colors) {
        std::scoped_lock lock(state_mutex_);
        configuration_.custom_colors = colors;
        state_.custom_colors = colors;
        settings_dirty_ = true;
    }

    void SetLanguage(LanguagePreference pref) {
        const std::string name(LanguagePreferenceName(pref));
        {
            std::scoped_lock lock(state_mutex_);
            if (state_.busy) return;
            configuration_.language = name;
            state_.language = name;
        }
        Queue(MessageId::LauncherStatusSavingSettings, [this, pref] {
            const auto resolved = ResolveUserLocale(pref);
            auto loaded = LoadHostCatalog(resolved.locale, runtime_directory_ / L"locales" / L"host");
            const auto saved = PersistConfigurationImpl();
            std::scoped_lock lock(state_mutex_);
            if (loaded.translator != nullptr) state_.translator = std::move(loaded.translator);
            if (!saved.Ok()) state_.settings_error = saved.message;
        });
    }

    void SetFrameRateLimit(int limit) {
        std::scoped_lock lock(state_mutex_);
        const int clamped = LauncherFrameRatePreset(static_cast<double>(limit));
        configuration_.frame_rate_limit = clamped;
        state_.frame_rate_limit = clamped;
        settings_dirty_ = true;
    }

    void SetBackground(const std::string& path, int mode) {
        {
            std::scoped_lock lock(state_mutex_);
            if (state_.busy) return;
            configuration_.artwork.background = path;
            configuration_.artwork.background_mode = std::clamp(mode, 0, 3);
            state_.artwork = configuration_.artwork;
        }
        Queue(MessageId::LauncherStatusSavingSettings, [this] {
            LauncherConfig copy;
            {
                std::scoped_lock lock(state_mutex_);
                copy = configuration_;
            }
            auto loaded = LoadLauncherTheme(runtime_directory_, copy, ++theme_revision_);
            const auto saved = PersistConfigurationImpl();
            std::scoped_lock lock(state_mutex_);
            state_.theme_layout = std::move(loaded);
            if (!saved.Ok()) state_.settings_error = saved.message;
        });
    }

    void ImportBackground(std::filesystem::path source) {
        Queue(MessageId::LauncherStatusSavingSettings, [this, source = std::move(source)] {
            std::error_code ec;
            const auto dest_dir = runtime_directory_ / L"assets" / L"images";
            std::filesystem::create_directories(dest_dir, ec);
            const auto dest_name = L"launcher-custom" + source.extension().wstring();
            const auto dest = dest_dir / dest_name;
            std::filesystem::copy_file(source, dest, std::filesystem::copy_options::overwrite_existing, ec);
            if (ec) {
                PublishSettingsFailure(ec.message());
                return;
            }
            const std::string rel = "assets/images/" + WideUtf8(dest_name);
            LauncherConfig copy;
            {
                std::scoped_lock lock(state_mutex_);
                configuration_.artwork.background = rel;
                if (configuration_.artwork.background_mode <= 0) configuration_.artwork.background_mode = 2;
                if (configuration_.artwork.surface_opacity < 0.0f) {
                    configuration_.artwork.surface_opacity = kPlatformUiLayoutSurfaceOpacityDefault;
                }
                state_.artwork = configuration_.artwork;
                copy = configuration_;
            }
            auto loaded = LoadLauncherTheme(runtime_directory_, copy, ++theme_revision_);
            const auto saved = PersistConfigurationImpl();
            std::scoped_lock lock(state_mutex_);
            state_.theme_layout = std::move(loaded);
            if (!saved.Ok()) state_.settings_error = saved.message;
        });
    }

    void SetSurfaceOpacity(float opacity) {
        const float clamped = std::clamp(opacity, 0.0f, 1.0f);
        {
            std::scoped_lock lock(state_mutex_);
            if (state_.busy) return;
            configuration_.artwork.surface_opacity = clamped;
            state_.artwork = configuration_.artwork;
        }
        Queue(MessageId::LauncherStatusSavingSettings, [this] {
            LauncherConfig copy;
            {
                std::scoped_lock lock(state_mutex_);
                copy = configuration_;
            }
            auto loaded = LoadLauncherTheme(runtime_directory_, copy, ++theme_revision_);
            const auto saved = PersistConfigurationImpl();
            std::scoped_lock lock(state_mutex_);
            state_.theme_layout = std::move(loaded);
            if (!saved.Ok()) state_.settings_error = saved.message;
        });
    }

    void SetToggleKey(std::uint32_t key) {
        Queue(MessageId::LauncherStatusSavingSettings, [this, key] {
            const std::wstring value = std::to_wstring(key);
            if (WritePrivateProfileStringW(L"Platform", L"ToggleKey", value.c_str(), ini_path_.c_str()) != FALSE) {
                std::scoped_lock lock(state_mutex_);
                state_.toggle_key = key;
                state_.message = MakeMessage(SettingsSavedMessageId());
                state_.message_kind = MessageKind::Success;
            }
        });
    }

    void FlushSettings() {
        bool need_save = false;
        {
            std::scoped_lock lock(state_mutex_);
            if (!settings_dirty_ || state_.busy) return;
            settings_dirty_ = false;
            need_save = true;
        }
        if (need_save) {
            const auto saved = PersistConfigurationImpl();
            if (!saved.Ok()) {
                std::scoped_lock lock(state_mutex_);
                state_.settings_error = saved.message;
            }
        }
    }

    void InjectIntoRunning() {
        Queue(InjectingStatusMessageId(), [this] {
            const auto snapshot = Snapshot();
            const auto runtime = ResolveLaunchRuntime();
            if (!runtime.Ok()) {
                PublishMessage(MessageId::LauncherStatusCoreUnavailable, MessageKind::Error, runtime.message);
                return;
            }
            DWORD target_pid = 0;
            for (const auto& proc : snapshot.processes) {
                if (proc.Compatible()) {
                    target_pid = proc.process_id;
                    break;
                }
            }
            if (target_pid == 0) {
                PublishMessage(MessageId::LauncherStatusNoProcesses, MessageKind::Error);
                return;
            }
            launcher::ManualMapOptions opts;
            opts.process_id = target_pid;
            opts.core_path = runtime.core_path;
            opts.runtime_root = runtime.runtime_root;
            opts.log_directory = runtime.runtime_root / L"logs";
            opts.timeout = std::chrono::seconds(30);
#if ABC_MANUAL_MAP_COMPATIBILITY
            opts.compatibility_mode = snapshot.compatibility_mode;
            const auto result = launcher::ManualMapRuntimeCore(opts);
#else
            opts.delivery = launcher::ManualMapDelivery::RemoteThread;
            const auto result = launcher::AttachToRunningProcess(opts);
#endif
            HandleAttachOutcome(target_pid, result, true);
        });
    }

    void LaunchAndAttach() {
        Queue(MessageId::LauncherStatusLaunchingAttach, [this] {
            const auto snapshot = Snapshot();
            const auto& client = ActiveClientSpec(snapshot.selected_client);
            const auto runtime = ResolveLaunchRuntime();
            if (!runtime.Ok()) {
                PublishMessage(MessageId::LauncherStatusCoreUnavailable, MessageKind::Error, runtime.message);
                return;
            }

            const std::filesystem::path rel_exe = client.relative_game_executable.empty()
                ? std::filesystem::path(client.game_executable)
                : client.relative_game_executable;
            const std::filesystem::path game_exe = snapshot.game_directory / rel_exe;
            const bool use_official = spec_.show_official_launcher_path && !snapshot.skip_official_launcher;
            if (use_official && client.require_launcher_approval && !snapshot.launcher_executable_approved) {
                std::scoped_lock lock(state_mutex_);
                state_.message = MakeMessage(MessageId::LauncherStatusLaunchAttachFailed,
                    {std::to_string(ERROR_FILE_NOT_FOUND)});
                state_.message_kind = MessageKind::Error;
                return;
            }
            const std::filesystem::path launch_exe = use_official ? snapshot.launcher_executable : game_exe;

            std::error_code ec;
            if (launch_exe.empty() || !std::filesystem::is_regular_file(launch_exe, ec) || ec) {
                PublishMessage(MessageId::LauncherStatusSelectGameDirectory, MessageKind::Error);
                return;
            }

            if (spec_.direct_launch_wait_and_attach &&
                (!spec_.show_official_launcher_path || snapshot.skip_official_launcher)) {
                STARTUPINFOW si{sizeof(STARTUPINFOW)};
                PROCESS_INFORMATION pi{};
                std::wstring cmd = L"\"" + launch_exe.wstring() + L"\"";
                if (!client.direct_launch_arguments.empty()) {
                    cmd += L" " + client.direct_launch_arguments;
                }
                const std::wstring cwd = launch_exe.parent_path().wstring();
                if (!CreateProcessW(launch_exe.c_str(), cmd.data(), nullptr, nullptr, FALSE, 0,
                                    nullptr, cwd.c_str(), &si, &pi)) {
                    const std::string err = std::to_string(GetLastError());
                    std::scoped_lock lock(state_mutex_);
                    state_.message = MakeMessage(MessageId::LauncherStatusLaunchAttachFailed, {err});
                    state_.message_kind = MessageKind::Error;
                    return;
                }
                const DWORD launched_pid = pi.dwProcessId;
                CloseHandle(pi.hThread);
                const HANDLE launched_process = pi.hProcess;

                DWORD attach_pid = 0;
                const auto deadline = std::chrono::steady_clock::now() + std::chrono::seconds(45);
                const auto stop = worker_.get_stop_token();
                while (!stop.stop_requested() && std::chrono::steady_clock::now() < deadline) {
                    const auto procs = launcher::EnumerateAttachableProcesses(client.game_executable);
                    for (const auto& p : procs) {
                        if (p.Compatible() && p.process_id == launched_pid) {
                            attach_pid = p.process_id;
                            break;
                        }
                    }
                    // Only fall back to another matching game process if the launched process has
                    // already exited (e.g. a bootstrapper spawned the real game child process).
                    if (attach_pid == 0 && WaitForSingleObject(launched_process, 0) == WAIT_OBJECT_0) {
                        for (const auto& p : procs) {
                            if (p.Compatible()) {
                                attach_pid = p.process_id;
                                break;
                            }
                        }
                    }
                    if (attach_pid != 0) break;
                    Sleep(300);
                }
                CloseHandle(launched_process);
                if (attach_pid == 0) {
                    std::scoped_lock lock(state_mutex_);
                    state_.message = MakeMessage(MessageId::LauncherStatusLaunchAttachFailed, {"1460"});
                    state_.message_kind = MessageKind::Error;
                    return;
                }
                Sleep(1200);
                launcher::ManualMapOptions opts;
                opts.process_id = attach_pid;
                opts.core_path = runtime.core_path;
                opts.runtime_root = runtime.runtime_root;
                opts.log_directory = runtime.runtime_root / L"logs";
                opts.timeout = std::chrono::seconds(30);
#if ABC_MANUAL_MAP_COMPATIBILITY
                opts.compatibility_mode = snapshot.compatibility_mode;
                const auto result = launcher::ManualMapRuntimeCore(opts);
#else
                opts.delivery = launcher::ManualMapDelivery::RemoteThread;
                const auto result = launcher::AttachToRunningProcess(opts);
#endif
                HandleAttachOutcome(attach_pid, result);
                return;
            }

            launcher::ManualMapLaunchOptions options;
            options.launcher_path = launch_exe;
            options.launcher_arguments = client.direct_launch_arguments;
            options.working_directory = launch_exe.parent_path();
            options.target_executable_name = client.game_executable;
            options.manual_map.core_path = runtime.core_path;
            options.manual_map.runtime_root = runtime.runtime_root;
            options.manual_map.log_directory = runtime.runtime_root / L"logs";
#if ABC_MANUAL_MAP_COMPATIBILITY
            options.manual_map.compatibility_mode = snapshot.compatibility_mode;
#endif
            const auto launch_result =
                launcher::LaunchAndManualMapRuntimeCore(options, worker_.get_stop_token());
            HandleAttachOutcome(launch_result.process_id, launch_result.mapping);
        });
    }

    void AutoCheckUpdates() {
        if (!spec_.enable_release_updates) return;
        {
            std::scoped_lock lock(state_mutex_);
            if (auto_check_done_ || !state_.update.auto_check || state_.theme_layout == nullptr) return;
            auto_check_done_ = true;
        }
        CheckForUpdates();
    }

    void CheckForUpdates() {
        if (!spec_.enable_release_updates) return;
        {
            std::scoped_lock lock(state_mutex_);
            if (state_.update.Busy()) return;
            state_.update.phase = LauncherUpdatePhase::Checking;
            state_.update.failure = LauncherUpdateFailure::None;
            state_.update.detail.clear();
        }
        if (update_check_worker_.joinable()) update_check_worker_.join();
        update_check_worker_ = std::jthread([this](std::stop_token stop) {
            const std::string api_url =
                "https://api.github.com/repos/" + launcher::release_metadata::kReleaseRepository + "/releases/latest";
            int status = 0;
            const std::string body = HttpGetUrl(api_url, &status, 8000, stop);
            if (stop.stop_requested()) return;
            std::shared_ptr<const Translator> current_translator;
            {
                std::scoped_lock lock(state_mutex_);
                current_translator = state_.translator;
            }
            decltype(launcher::ParseLatestRelease(body)) release;
            std::vector<LauncherExternalLink> extra_links;
            if (status == 200) {
                release = launcher::ParseLatestRelease(body);
                if (release && spec_.extract_update_links && current_translator != nullptr) {
                    extra_links = spec_.extract_update_links(body, *current_translator);
                }
            }
            std::scoped_lock lock(state_mutex_);
            if (status == 0) {
                state_.update.phase = LauncherUpdatePhase::Failed;
                state_.update.failure = LauncherUpdateFailure::Network;
                return;
            }
            if (status == 403 || status == 429) {
                state_.update.phase = LauncherUpdatePhase::Failed;
                state_.update.failure = LauncherUpdateFailure::RateLimited;
                state_.update.http_status = status;
                return;
            }
            if (status != 200) {
                state_.update.phase = LauncherUpdatePhase::Failed;
                state_.update.failure = LauncherUpdateFailure::Http;
                state_.update.http_status = status;
                return;
            }
            if (!release) {
                state_.update.phase = LauncherUpdatePhase::Failed;
                state_.update.failure = LauncherUpdateFailure::NotRelease;
                state_.update.http_status = status;
                return;
            }
            state_.update.remote_tag = release->tag;
            state_.update.remote_version = release->version;
            state_.update.page_url = release->page_url;
            state_.update.notes = release->notes;
            state_.update.extra_links = std::move(extra_links);
            if (const auto* asset = launcher::FindRuntimeAsset(*release)) {
                state_.update.asset = *asset;
            }
            const auto cmp = launcher::CompareRelease(abi::kSDK_VERSION_STRING, *release);
            state_.update.phase = cmp == launcher::ReleaseComparison::Newer
                ? LauncherUpdatePhase::Available
                : LauncherUpdatePhase::UpToDate;
        });
    }

    void InstallUpdate() {
        Queue(MessageId::LauncherUpdateDownloading, [this] {
            launcher::ReleaseAsset asset;
            {
                std::scoped_lock lock(state_mutex_);
                asset = state_.update.asset;
                state_.update.phase = LauncherUpdatePhase::Downloading;
            }
            const auto archive = payload_root_ / L".launcher-update.zip";
            const auto staging = payload_root_ / L".launcher-update-staging";
            if (!DownloadUrlToFile(asset.download_url, archive, &g_update_download)) {
                std::scoped_lock lock(state_mutex_);
                state_.update.phase = LauncherUpdatePhase::Failed;
                state_.update.failure = LauncherUpdateFailure::Install;
                state_.update.detail = "download failed";
                return;
            }
            {
                std::scoped_lock lock(state_mutex_);
                state_.update.phase = LauncherUpdatePhase::Installing;
            }
            const auto verified = launcher::VerifyReleasePackage(archive, asset);
            if (!verified.Ok()) {
                std::error_code ec;
                std::filesystem::remove(archive, ec);
                std::scoped_lock lock(state_mutex_);
                state_.update.phase = LauncherUpdatePhase::Failed;
                state_.update.failure = LauncherUpdateFailure::Install;
                state_.update.detail = "package checksum verification failed";
                return;
            }
            std::error_code ec;
            std::filesystem::remove_all(staging, ec);
            const auto extracted = ExtractZip(archive, staging);
            std::filesystem::remove(archive, ec);
            if (!extracted.Ok()) {
                std::filesystem::remove_all(staging, ec);
                std::scoped_lock lock(state_mutex_);
                state_.update.phase = LauncherUpdatePhase::Failed;
                state_.update.failure = LauncherUpdateFailure::Install;
                state_.update.detail = extracted.message;
                return;
            }
            const auto published = launcher::PublishStagedRelease(staging, payload_root_);
            std::filesystem::remove_all(staging, ec);
            std::scoped_lock lock(state_mutex_);
            if (!published.Ok()) {
                state_.update.phase = LauncherUpdatePhase::Failed;
                state_.update.failure = LauncherUpdateFailure::Install;
                state_.update.detail = published.failure;
                return;
            }
            state_.update.phase = LauncherUpdatePhase::Installed;
            if (published.restart_required) {
                state_.restart_pending = true;
            }
        });
    }

private:
    using Work = std::function<void()>;
    struct WorkItem final { Work run; bool owns_busy{true}; };

    void HandleAttachOutcome(DWORD pid, const launcher::ManualMapResult& result, bool is_live_inject = false) {
        bool should_close = false;
        if (result.Ok()) {
            {
                std::scoped_lock lock(state_mutex_);
                should_close = configuration_.close_after_attach;
            }
            if (!should_close) RefreshProcessesImpl(ProcessAnnounce::Never);
        }
        {
            std::scoped_lock lock(state_mutex_);
            if (result.Ok()) {
                state_.attached_process = pid;
                const std::string pid_str = std::to_string(pid);
                state_.message = MakeMessage(
                    is_live_inject ? InjectedStatusMessageId() : MessageId::LauncherStatusLaunchAttached,
                    {pid_str});
                state_.message_kind = MessageKind::Success;
                if (should_close) state_.close_pending = true;
            } else {
                const std::string err = std::to_string(result.win32_error);
                state_.message = MakeMessage(
                    is_live_inject ? InjectFailedStatusMessageId() : MessageId::LauncherStatusLaunchAttachFailed,
                    {err}, result.message);
                state_.message_kind = MessageKind::Error;
            }
        }
        if (should_close) {
            if (const HWND hwnd = window_.load(std::memory_order_acquire); hwnd != nullptr) {
                PostMessageW(hwnd, WM_CLOSE, 0, 0);
            }
        }
    }

    RuntimeLaunchResult ResolveLaunchRuntime() const {
        auto res = ResolveRuntimeLaunch({runtime_directory_});
        if (res.Ok()) return res;
        // Also support flat build-tree layout where <Brand>.Core.dll sits right beside the launcher.
        auto flat = ResolveRuntimeLaunch({payload_root_});
        if (flat.Ok()) {
            std::error_code ec;
            if (std::filesystem::is_directory(runtime_directory_, ec) && !ec) {
                flat.runtime_root = runtime_directory_;
            }
            return flat;
        }
        return res;
    }

    void PublishMessage(MessageId id, MessageKind kind, std::string detail = {}) {
        std::scoped_lock lock(state_mutex_);
        state_.message = MakeMessage(id, {}, std::move(detail));
        state_.message_kind = kind;
    }

    void PublishSettingsFailure(std::string detail) {
        std::scoped_lock lock(state_mutex_);
        state_.settings_error = detail;
        state_.message = MakeMessage(MessageId::LauncherStatusUnexpectedFailure, {}, std::move(detail));
        state_.message_kind = MessageKind::Error;
    }

    bool Queue(MessageId activity, Work work) {
        {
            std::scoped_lock lock(state_mutex_);
            if (state_.busy) return false;
            state_.busy = true;
            state_.message = MakeMessage(activity);
            state_.message_kind = MessageKind::Neutral;
        }
        {
            std::scoped_lock lock(queue_mutex_);
            queue_.push_back({std::move(work), true});
        }
        queue_changed_.notify_one();
        return true;
    }

    void WorkerMain(std::stop_token stop) {
        while (!stop.stop_requested()) {
            WorkItem work{};
            {
                std::unique_lock lock(queue_mutex_);
                queue_changed_.wait(lock, stop, [this] { return !queue_.empty(); });
                if (stop.stop_requested()) break;
                work = std::move(queue_.front());
                queue_.pop_front();
            }
            try {
                work.run();
            } catch (...) {
                std::scoped_lock lock(state_mutex_);
                if (work.owns_busy || !state_.busy) {
                    state_.message = MakeMessage(MessageId::LauncherStatusUnexpectedFailure);
                    state_.message_kind = MessageKind::Error;
                }
            }
            if (work.owns_busy) {
                std::scoped_lock lock(state_mutex_);
                state_.busy = false;
            }
        }
    }

    void ReconcileClientPathsImpl(std::string_view key) {
        const auto& client = ActiveClientSpec(key);
        if (!client.discover_paths) return;
        LauncherClientPaths preferred;
        {
            std::scoped_lock lock(state_mutex_);
            preferred = configuration_.ForClient(key);
        }
        const auto discovered = client.discover_paths(preferred);
        std::scoped_lock lock(state_mutex_);
        auto& target = configuration_.ForClient(key);
        const bool keep_approval = target.launcher_executable_approved &&
            PathsEqual(target.launcher_executable, discovered.launcher_executable);
        target = discovered;
        target.launcher_executable_approved = keep_approval;
        if (state_.selected_client == key) {
            state_.game_directory = discovered.game_directory;
            state_.launcher_executable = discovered.launcher_executable;
            state_.launcher_executable_approved = keep_approval;
        }
    }

    void InitializePathsImpl() {
        launcher::RemoveUpdateLeftovers(payload_root_);
        for (const auto& client : spec_.clients) {
            ReconcileClientPathsImpl(client.key);
        }
        {
            std::scoped_lock lock(state_mutex_);
            const auto& selected = configuration_.ForClient(state_.selected_client);
            state_.game_directory = selected.game_directory;
            state_.launcher_executable = selected.launcher_executable;
        }
        const auto ini_cfg = AnalyzerConfig::Load(ini_path_);
        {
            std::scoped_lock lock(state_mutex_);
            state_.toggle_key = ini_cfg.platform_toggle_key;
        }
        const auto saved = PersistConfigurationImpl();
        LauncherConfig cfg_copy;
        {
            std::scoped_lock lock(state_mutex_);
            cfg_copy = configuration_;
        }
        auto theme = LoadLauncherTheme(runtime_directory_, cfg_copy, ++theme_revision_);
        {
            std::scoped_lock lock(state_mutex_);
            state_.theme_layout = std::move(theme);
        }
        RefreshProcessesImpl();
        if (!saved.Ok()) {
            PublishMessage(MessageId::LauncherStatusUnexpectedFailure, MessageKind::Error, saved.message);
        }
    }

    LauncherConfigSaveResult PersistConfigurationImpl() const {
        LauncherConfig copy;
        {
            std::scoped_lock lock(state_mutex_);
            copy = configuration_;
        }
        if (spec_.save_config) {
            return spec_.save_config(payload_root_, copy);
        }
        return SaveLauncherConfig(configuration_path_, copy);
    }

    void RefreshProcessesImpl(
        ProcessAnnounce announce = ProcessAnnounce::Always,
        std::optional<std::string> polled_client = std::nullopt) {
        std::string key;
        {
            std::scoped_lock lock(state_mutex_);
            key = polled_client.value_or(state_.selected_client);
        }
        const auto& client = ActiveClientSpec(key);
        auto processes = launcher::EnumerateAttachableProcesses(client.game_executable);
        const auto runtime = ResolveLaunchRuntime();
        const bool core_available = runtime.Ok();
        std::scoped_lock lock(state_mutex_);
        if (state_.selected_client != key || (polled_client && state_.busy)) return;
        const bool had_processes = !state_.processes.empty();
        state_.processes = std::move(processes);
        state_.core_available = core_available;
        state_.runtime_version = runtime.version;
        state_.runtime_message = runtime.message;
        if (std::none_of(state_.processes.begin(), state_.processes.end(), [this](const auto& p) {
                return p.process_id == state_.attached_process;
            })) {
            state_.attached_process = 0;
        }
        if (announce == ProcessAnnounce::Never) return;
        if (announce == ProcessAnnounce::OnChange && had_processes == !state_.processes.empty()) return;
        if (!core_available) {
            state_.message = MakeMessage(MessageId::LauncherStatusCoreUnavailable, {}, runtime.message);
            state_.message_kind = MessageKind::Error;
        } else if (state_.processes.empty()) {
            state_.message = MakeMessage(MessageId::LauncherStatusNoProcesses);
            state_.message_kind = MessageKind::Neutral;
        } else {
            const std::string pid = std::to_string(state_.attached_process != 0
                ? state_.attached_process : state_.processes.front().process_id);
            state_.message = MakeMessage(state_.attached_process != 0
                ? MessageId::LauncherStatusLaunchAttached
                : MessageId::LauncherStatusProcessFound, {pid});
            state_.message_kind = MessageKind::Neutral;
        }
    }

    std::filesystem::path payload_root_;
    std::filesystem::path runtime_directory_;
    std::filesystem::path ini_path_;
    std::filesystem::path configuration_path_;
    const LauncherAppSpec& spec_;
    mutable std::mutex state_mutex_;
    LauncherConfig configuration_;
    LauncherSnapshot state_;
    bool settings_dirty_{};
    std::uint64_t theme_revision_{};
    std::mutex queue_mutex_;
    std::condition_variable_any queue_changed_;
    std::deque<WorkItem> queue_;
    std::chrono::steady_clock::time_point last_process_poll_{};
    bool auto_check_done_{};
    std::jthread update_check_worker_;
    std::atomic<HWND> window_{nullptr};
    std::jthread worker_;
};

struct Graphics final {
    ComPtr<ID3D11Device> device;
    ComPtr<ID3D11DeviceContext> context;
    ComPtr<IDXGISwapChain1> swap_chain;
    DesktopSurface desktop_surface;
    ComPtr<ID3D11RenderTargetView> render_target;
    ComPtr<ID3D11ShaderResourceView> logo;
    UINT logo_source_extent{};
    UINT logo_mip{UINT_MAX};
    std::uint64_t theme_revision{};
    ComPtr<ID3D11ShaderResourceView> theme_background;
    std::vector<ComPtr<ID3D11ShaderResourceView>> theme_stickers;
    bool redraw_required{true};
};

struct LauncherDrawing final {
    std::vector<std::vector<std::byte>> lists;
    std::vector<std::byte> scratch;
    int saved_lists{};
    ImRect previous_overlay{};

    int Compare(const ImDrawData& data, const bool force) {
        const int count = data.CmdListsCount;
        const int previous = static_cast<int>(lists.size());
        int first_change = force ? 0 : (std::min)(previous, count);
        lists.resize(count);
        for (int i = 0; i < count; ++i) {
            scratch.clear();
            const bool reusable = glass::AppendDrawListSnapshot(*data.CmdLists[i], scratch);
            if (!reusable || scratch != lists[i]) {
                first_change = (std::min)(first_change, i);
                if (!reusable) scratch.clear();
                lists[i].swap(scratch);
            }
        }
        if (first_change < saved_lists) saved_lists = 0;
        if (!force && previous == count && first_change == count) return -1;
        return first_change;
    }

    static void BuildRange(ImDrawData& batch, const ImDrawData& data, const int first, const int end) {
        batch.Valid = true;
        batch.DisplayPos = data.DisplayPos;
        batch.DisplaySize = data.DisplaySize;
        batch.FramebufferScale = data.FramebufferScale;
        batch.OwnerViewport = data.OwnerViewport;
        for (int i = first; i < end; ++i) batch.AddDrawList(data.CmdLists[i]);
    }

    std::optional<RECT> Render(Graphics& graphics, const ImDrawData& data, const int first_change) {
        const bool restore = saved_lists > 0 &&
            (saved_lists == first_change || first_change == data.CmdListsCount);
        if (!restore) {
            graphics.context->ClearRenderTargetView(graphics.render_target.Get(), kDesktopClearColor);
            if (first_change > 0) {
                ImDrawData underlay;
                BuildRange(underlay, data, 0, first_change);
                glass::RenderDrawData(graphics.context.Get(), &underlay, graphics.render_target.Get());
                saved_lists = glass::SaveDesktopLayer(graphics.render_target.Get()) ? first_change : 0;
            }
        }
        ImDrawData overlay;
        BuildRange(overlay, data, restore ? saved_lists : first_change, data.CmdListsCount);
        const ImRect bounds = glass::BoundDesktopCaptures(overlay);
        std::optional<RECT> damage;
        if (restore) {
            ImRect changed = previous_overlay;
            changed.Add(bounds);
            if (changed.IsInverted()) changed = ImRect(0, 0, data.DisplaySize.x, data.DisplaySize.y);
            damage = RECT{
                static_cast<LONG>(std::floor(changed.Min.x)),
                static_cast<LONG>(std::floor(changed.Min.y)),
                static_cast<LONG>(std::ceil(changed.Max.x)),
                static_cast<LONG>(std::ceil(changed.Max.y)),
            };
            glass::RestoreDesktopLayer(graphics.render_target.Get(), *damage);
        }
        previous_overlay = bounds;
        if (overlay.CmdListsCount > 0) {
            glass::RenderDrawData(graphics.context.Get(), &overlay, graphics.render_target.Get());
        }
        return damage;
    }
};

Graphics* g_graphics{};
float g_launcher_dpi_scale{1.0f};
bool g_launcher_dpi_changed{};
bool g_launcher_hotkey_capture{};
bool g_update_prompt_requested{};
std::function<bool(HWND, UINT, WPARAM, LPARAM)> g_window_message_filter;
std::optional<std::uint32_t> g_launcher_captured_hotkey;

float DpiScale(UINT dpi) noexcept {
    return static_cast<float>(dpi == 0 ? 96U : dpi) / kDefaultDpi;
}

float Scale(float value) noexcept { return std::round(value * g_launcher_dpi_scale); }
ImVec2 Scale(float x, float y) noexcept { return ImVec2(Scale(x), Scale(y)); }
float ButtonHeight(float logical_height) noexcept {
    return (std::max)(Scale(logical_height), ImGui::GetFrameHeight());
}

bool IsLauncherHotkeyModifier(const std::uint32_t key) noexcept {
    return key == VK_SHIFT || key == VK_CONTROL || key == VK_MENU ||
        key == VK_LCONTROL || key == VK_RCONTROL || key == VK_LMENU || key == VK_RMENU;
}

void BeginLauncherHotkeyCapture() {
    g_launcher_hotkey_capture = true;
    g_launcher_captured_hotkey.reset();
}

std::optional<std::uint32_t> CaptureLauncherHotkey() {
    if (!g_launcher_captured_hotkey) return std::nullopt;
    const auto key = *g_launcher_captured_hotkey;
    g_launcher_captured_hotkey.reset();
    return key;
}

bool HandleLauncherHotkeyMessage(UINT message, WPARAM wparam, LPARAM) noexcept {
    if (!g_launcher_hotkey_capture) return false;
    if (message == WM_KEYDOWN || message == WM_SYSKEYDOWN) {
        const auto key = static_cast<std::uint32_t>(wparam);
        if (key == VK_ESCAPE) {
            g_launcher_hotkey_capture = false;
            return true;
        }
        if (!IsLauncherHotkeyModifier(key)) {
            g_launcher_captured_hotkey = key;
            g_launcher_hotkey_capture = false;
        }
        return true;
    }
    return false;
}

void AdjustLauncherStartupPosition(HWND window) noexcept {
    RECT bounds{};
    if (!GetWindowRect(window, &bounds)) return;
    MONITORINFO monitor{sizeof(monitor)};
    if (!GetMonitorInfoW(MonitorFromWindow(window, MONITOR_DEFAULTTONEAREST), &monitor)) return;
    const int band_top = static_cast<int>(Scale(kLauncherBandTop));
    const int canvas_height = bounds.bottom - bounds.top - band_top;
    const int window_y = (std::max)(monitor.rcWork.top,
        monitor.rcWork.top + (monitor.rcWork.bottom - monitor.rcWork.top - canvas_height) / 2 - band_top);
    static_cast<void>(SetWindowPos(window, nullptr, bounds.left, window_y, 0, 0,
        SWP_NOSIZE | SWP_NOACTIVATE | SWP_NOZORDER));
}

void ApplyLauncherDpiScale() noexcept {
    ImGuiIO& io = ImGui::GetIO();
    if (io.FontDefault != nullptr && io.FontDefault->FontSize > 0.0f) {
        io.FontDefault->Scale = PlatformUiBaseFontSize() / io.FontDefault->FontSize;
    }
    io.FontGlobalScale = g_launcher_dpi_scale * kLauncherFontScale;
    ApplyPlatformUiStyle();
    const auto surface = PlatformUiSurfaceColor();
    if (0.2126f * surface.red + 0.7152f * surface.green + 0.0722f * surface.blue >= 0.5f) {
        ImGui::GetStyle().Colors[ImGuiCol_Text] = ImVec4(0.0f, 0.0f, 0.0f, 1.0f);
        ImGui::GetStyle().Colors[ImGuiCol_TextDisabled] = kLauncherMutedInkLightSurface;
    }
    if (glass::Active()) ImGui::GetStyle().Colors[ImGuiCol_PopupBg].w = 0.0f;
    ImGui::GetStyle().Colors[ImGuiCol_ModalWindowDimBg] = ImVec4(0.0f, 0.0f, 0.0f, 0.0f);
    g_launcher_dpi_changed = false;
    if (g_graphics != nullptr) g_graphics->redraw_required = true;
}

bool CreateRenderTarget(Graphics& graphics) {
    ComPtr<ID3D11Texture2D> back_buffer;
    if (FAILED(graphics.swap_chain->GetBuffer(0, IID_PPV_ARGS(&back_buffer)))) return false;
    graphics.redraw_required = true;
    return SUCCEEDED(graphics.device->CreateRenderTargetView(
        back_buffer.Get(), nullptr, &graphics.render_target));
}

bool CreateGraphics(HWND window, Graphics& graphics) {
    constexpr D3D_FEATURE_LEVEL levels[]{D3D_FEATURE_LEVEL_11_0, D3D_FEATURE_LEVEL_10_0};
    D3D_FEATURE_LEVEL selected{};
    if (FAILED(D3D11CreateDevice(nullptr, D3D_DRIVER_TYPE_HARDWARE, nullptr,
            D3D11_CREATE_DEVICE_BGRA_SUPPORT, levels, static_cast<UINT>(std::size(levels)),
            D3D11_SDK_VERSION, &graphics.device, &selected, &graphics.context))) {
        return false;
    }
    RECT client{};
    if (!GetClientRect(window, &client)) return false;
    return SUCCEEDED(graphics.desktop_surface.Create(window, graphics.device.Get(),
        static_cast<UINT>(client.right - client.left), static_cast<UINT>(client.bottom - client.top),
        graphics.swap_chain)) && CreateRenderTarget(graphics);
}

void SelectLogoMip(Graphics& graphics) {
    if (graphics.logo == nullptr || graphics.logo_source_extent == 0) return;
    const float ratio = static_cast<float>(graphics.logo_source_extent) / Scale(48.0f);
    const UINT mip = ratio > 1.0f ? static_cast<UINT>(std::floor(std::log2(ratio))) : 0;
    if (mip == graphics.logo_mip) return;
    ComPtr<ID3D11Resource> texture;
    graphics.logo->GetResource(&texture);
    D3D11_SHADER_RESOURCE_VIEW_DESC description{};
    graphics.logo->GetDesc(&description);
    description.Texture2D.MostDetailedMip = mip;
    description.Texture2D.MipLevels = 1;
    ComPtr<ID3D11ShaderResourceView> selected;
    if (SUCCEEDED(graphics.device->CreateShaderResourceView(texture.Get(), &description, &selected))) {
        graphics.logo = std::move(selected);
        graphics.logo_mip = mip;
        graphics.redraw_required = true;
    }
}

void LoadLogo(Graphics& graphics, const LauncherAppSpec& spec) {
    std::span<const std::uint8_t> encoded = spec.logo_png;
    if (encoded.empty()) {
        const HRSRC resource = FindResourceW(
            GetModuleHandleW(nullptr), MAKEINTRESOURCEW(spec.logo_resource_id), RT_RCDATA);
        if (resource != nullptr) {
            const HGLOBAL loaded = LoadResource(GetModuleHandleW(nullptr), resource);
            const DWORD size = SizeofResource(GetModuleHandleW(nullptr), resource);
            const void* data = loaded == nullptr ? nullptr : LockResource(loaded);
            if (data != nullptr && size != 0) {
                encoded = std::span(static_cast<const std::uint8_t*>(data), size);
            }
        }
    }
    if (encoded.empty()) return;
    const auto decoded = DecodeUiImageRgba8(encoded);
    if (!decoded) return;
    D3D11_TEXTURE2D_DESC description{};
    description.Width = decoded.image.width;
    description.Height = decoded.image.height;
    description.MipLevels = 0;
    description.ArraySize = 1;
    description.Format = DXGI_FORMAT_R8G8B8A8_UNORM;
    description.SampleDesc.Count = 1;
    description.Usage = D3D11_USAGE_DEFAULT;
    description.BindFlags = D3D11_BIND_SHADER_RESOURCE | D3D11_BIND_RENDER_TARGET;
    description.MiscFlags = D3D11_RESOURCE_MISC_GENERATE_MIPS;
    ComPtr<ID3D11Texture2D> texture;
    if (SUCCEEDED(graphics.device->CreateTexture2D(&description, nullptr, &texture))) {
        graphics.context->UpdateSubresource(texture.Get(), 0, nullptr,
            decoded.image.pixels.data(), decoded.image.width * 4U, 0);
        if (SUCCEEDED(graphics.device->CreateShaderResourceView(texture.Get(), nullptr, &graphics.logo))) {
            graphics.context->GenerateMips(graphics.logo.Get());
            graphics.logo_source_extent = (std::max)(decoded.image.width, decoded.image.height);
            graphics.logo_mip = UINT_MAX;
            SelectLogoMip(graphics);
        }
    }
}

ComPtr<ID3D11ShaderResourceView> UploadThemeImage(Graphics& graphics, UiRgba8Image& image) {
    ComPtr<ID3D11ShaderResourceView> view;
    if (image.pixels.empty() || image.width == 0 || image.height == 0) return view;
    D3D11_TEXTURE2D_DESC description{};
    description.Width = image.width;
    description.Height = image.height;
    description.MipLevels = 0;
    description.ArraySize = 1;
    description.Format = DXGI_FORMAT_R8G8B8A8_UNORM;
    description.SampleDesc.Count = 1;
    description.Usage = D3D11_USAGE_DEFAULT;
    description.BindFlags = D3D11_BIND_SHADER_RESOURCE | D3D11_BIND_RENDER_TARGET;
    description.MiscFlags = D3D11_RESOURCE_MISC_GENERATE_MIPS;
    ComPtr<ID3D11Texture2D> texture;
    if (SUCCEEDED(graphics.device->CreateTexture2D(&description, nullptr, &texture))) {
        graphics.context->UpdateSubresource(texture.Get(), 0, nullptr, image.pixels.data(), image.width * 4U, 0);
        if (SUCCEEDED(graphics.device->CreateShaderResourceView(texture.Get(), nullptr, &view))) {
            graphics.context->GenerateMips(view.Get());
        }
    }
    std::vector<std::uint8_t>{}.swap(image.pixels);
    return view;
}

void UploadLauncherTheme(Graphics& graphics, const std::shared_ptr<const LauncherTheme>& theme) {
    if (theme == nullptr || graphics.theme_revision == theme->revision) return;
    graphics.theme_revision = theme->revision;
    graphics.theme_background = UploadThemeImage(graphics, theme->background);
    graphics.theme_stickers.clear();
    graphics.theme_stickers.reserve(theme->stickers.size());
    for (auto& image : theme->stickers) {
        graphics.theme_stickers.push_back(UploadThemeImage(graphics, image));
    }
    graphics.redraw_required = true;
}

void DrawLauncherThemeImages(
    Graphics& graphics, const std::shared_ptr<const LauncherTheme>& theme,
    const ImVec2 origin, const ImVec2 size, const bool front) {
    if (theme == nullptr) return;
    const auto& layout = theme->layout;
    const auto tint = [](const PlatformUiColor& color, const float alpha) {
        return ImGui::ColorConvertFloat4ToU32(
            ImVec4(color.red, color.green, color.blue, color.alpha * alpha));
    };
    ImDrawList* const list = front ? ImGui::GetForegroundDrawList() : ImGui::GetWindowDrawList();
    if (list == nullptr) return;
    list->PushClipRect(origin, ImVec2(origin.x + size.x, origin.y + size.y), true);
    const float body_rounding = ImGui::GetStyle().WindowRounding;
    if (!front) {
        list->AddRectFilled(origin, ImVec2(origin.x + size.x, origin.y + size.y),
            tint(PlatformUiSurfaceColor(), 1.0f), body_rounding);
    }
    if (!front && graphics.theme_background != nullptr &&
        theme->background.width != 0 && theme->background.height != 0) {
        const auto placement = ComputePlatformUiBackgroundPlacement(
            layout.background.mode,
            static_cast<float>(theme->background.width),
            static_cast<float>(theme->background.height),
            origin.x, origin.y, size.x, size.y);
        if (placement.Visible()) {
            const bool covers_body = placement.x <= origin.x + 0.5f &&
                placement.y <= origin.y + 0.5f &&
                placement.x + placement.width >= origin.x + size.x - 0.5f &&
                placement.y + placement.height >= origin.y + size.y - 0.5f;
            list->AddImageRounded(
                static_cast<ImTextureID>(reinterpret_cast<std::uintptr_t>(graphics.theme_background.Get())),
                ImVec2(placement.x, placement.y),
                ImVec2(placement.x + placement.width, placement.y + placement.height),
                ImVec2(placement.uv0_x, placement.uv0_y),
                ImVec2(placement.uv1_x, placement.uv1_y),
                tint(layout.background.tint, layout.background.opacity),
                covers_body ? body_rounding : 0.0f);
        }
    }
    if (!front) {
        const bool wallpaper = graphics.theme_background != nullptr &&
            layout.background.mode != PlatformUiBackgroundMode::Disabled;
        const float veil_alpha = wallpaper ? GetPlatformUiSurfaceAlpha() : 1.0f;
        if (veil_alpha > 0.0f) {
            list->AddRectFilled(origin, ImVec2(origin.x + size.x, origin.y + size.y),
                tint(PlatformUiSurfaceColor(), veil_alpha), body_rounding);
        }
    }
    list->PopClipRect();
    list->PushClipRect(ImVec2(-8192.0f, -8192.0f), ImVec2(8192.0f, 8192.0f), false);
    if (front) list->PushClipRect(origin, ImVec2(origin.x + size.x, origin.y + size.y), true);
    for (std::size_t index = 0;
         index < layout.stickers.size() && index < graphics.theme_stickers.size(); ++index) {
        const auto& sticker = layout.stickers[index];
        if ((sticker.layer == PlatformUiStickerLayer::Front) != front) continue;
        if (graphics.theme_stickers[index] == nullptr) continue;
        const ImVec2 image_size(static_cast<float>(theme->stickers[index].width),
            static_cast<float>(theme->stickers[index].height));
        PlatformUiSticker fitted = sticker;
        if (fitted.width > 0.0f && fitted.height > 0.0f) fitted.height = 0.0f;
        const auto placement = ComputePlatformUiStickerPlacement(
            fitted, image_size.x, image_size.y, size.x, size.y);
        if (!placement.Visible()) continue;
        const ImTextureID texture = static_cast<ImTextureID>(
            reinterpret_cast<std::uintptr_t>(graphics.theme_stickers[index].Get()));
        const ImU32 color = tint(sticker.tint, sticker.opacity);
        const ImVec2 position(origin.x + placement.x, origin.y + placement.y);
        if (placement.rotation == 0.0f) {
            list->AddImage(texture, position,
                ImVec2(position.x + placement.width, position.y + placement.height),
                ImVec2(placement.uv0_x, placement.uv0_y),
                ImVec2(placement.uv1_x, placement.uv1_y), color);
            continue;
        }
        const auto quad = ComputePlatformUiImageQuad(placement);
        list->AddImageQuad(texture,
            ImVec2(origin.x + quad.x[0], origin.y + quad.y[0]),
            ImVec2(origin.x + quad.x[1], origin.y + quad.y[1]),
            ImVec2(origin.x + quad.x[2], origin.y + quad.y[2]),
            ImVec2(origin.x + quad.x[3], origin.y + quad.y[3]),
            ImVec2(quad.u[0], quad.v[0]), ImVec2(quad.u[1], quad.v[1]),
            ImVec2(quad.u[2], quad.v[2]), ImVec2(quad.u[3], quad.v[3]), color);
    }
    if (front) list->PopClipRect();
    list->PopClipRect();
}

LRESULT WINAPI WindowProc(HWND window, UINT message, WPARAM wparam, LPARAM lparam) {
    if (g_window_message_filter && g_window_message_filter(window, message, wparam, lparam)) return 0;
    if (HandleLauncherHotkeyMessage(message, wparam, lparam)) return 0;
    if (ImGui_ImplWin32_WndProcHandler(window, message, wparam, lparam)) return TRUE;
    switch (message) {
    case WM_NCCALCSIZE:
        if (wparam != 0) return 0;
        break;
    case WM_NCHITTEST: {
        POINT point{GET_X_LPARAM(lparam), GET_Y_LPARAM(lparam)};
        RECT client{};
        const bool in_client = ScreenToClient(window, &point) && GetClientRect(window, &client);
        const bool caption_control = in_client && point.y >= Scale(kLauncherBandTop) &&
            point.y < Scale(kLauncherBandTop) + Scale(kCaptionHeight) &&
            point.x >= client.right - Scale(98.0f);
        return FrameHitTest(window, lparam, caption_control);
    }
    case WM_SIZE:
        if (g_graphics != nullptr && g_graphics->swap_chain != nullptr && wparam != SIZE_MINIMIZED) {
            g_graphics->render_target.Reset();
            if (SUCCEEDED(g_graphics->swap_chain->ResizeBuffers(
                    0, LOWORD(lparam), HIWORD(lparam), DXGI_FORMAT_UNKNOWN, 0))) {
                static_cast<void>(CreateRenderTarget(*g_graphics));
            }
        }
        return 0;
    case WM_DPICHANGED: {
        g_launcher_dpi_scale = DpiScale(HIWORD(wparam));
        g_launcher_dpi_changed = true;
        const auto* suggested = reinterpret_cast<const RECT*>(lparam);
        if (suggested != nullptr) {
            static_cast<void>(SetWindowPos(window, nullptr, suggested->left, suggested->top,
                suggested->right - suggested->left, suggested->bottom - suggested->top,
                SWP_NOACTIVATE | SWP_NOZORDER));
        }
        return 0;
    }
    case WM_GETMINMAXINFO: {
        auto* limits = reinterpret_cast<MINMAXINFO*>(lparam);
        ConstrainMaximizedToWorkArea(window, *limits);
        limits->ptMinTrackSize = {
            static_cast<LONG>(Scale(720.0f)),
            static_cast<LONG>(Scale(560.0f) + Scale(kLauncherBandTop))};
        return 0;
    }
    case WM_SYSCOMMAND:
        if ((wparam & 0xfff0U) == SC_KEYMENU) return 0;
        break;
    case WM_DESTROY:
        PostQuitMessage(0);
        return 0;
    default:
        break;
    }
    return DefWindowProcW(window, message, wparam, lparam);
}

const char* Text(const Translator& translator, MessageId id) noexcept {
    return translator.Text(id).data();
}

std::string StableLabel(const Translator& translator, MessageId id, std::string_view stable_id) {
    return StableDisplayLabel(translator.Text(id), stable_id);
}

std::string Format(const Translator& translator, MessageId id,
    std::initializer_list<std::string_view> arguments) {
    return translator.Format(id, std::span<const std::string_view>(arguments.begin(), arguments.size()));
}

bool LauncherSurfaceIsLight() noexcept {
    const auto surface = PlatformUiSurfaceColor();
    return 0.2126f * surface.red + 0.7152f * surface.green + 0.0722f * surface.blue >= 0.5f;
}

ImVec4 LauncherInk() noexcept {
    return LauncherSurfaceIsLight() ? ImVec4(0.0f, 0.0f, 0.0f, 1.0f) : ThemeColor(PlatformUiTheme().text);
}

ImVec4 LauncherMutedInk() noexcept {
    return LauncherSurfaceIsLight() ? kLauncherMutedInkLightSurface : ThemeColor(PlatformUiTheme().text_muted);
}

std::string RenderMessage(const Translator& translator, const LauncherMessage& message) {
    std::string result;
    if (message.id) {
        std::vector<std::string_view> args;
        args.reserve(message.arguments.size());
        for (const auto& a : message.arguments) args.push_back(a);
        result = args.empty() ? std::string(translator.Text(*message.id))
                              : translator.Format(*message.id, args);
    } else {
        result = message.literal;
    }
    if (!message.detail.empty()) result += " — " + message.detail;
    return result;
}

void Tooltip(const char* text) {
    if (ImGui::IsItemHovered(ImGuiHoveredFlags_AllowWhenDisabled)) ImGui::SetTooltip("%s", text);
}

struct LauncherChipStyle final {
    ImVec4 tint{};
    ImVec4 ink{};
    float tint_strength{-1.0f};
};

bool LauncherChip(const char* label, ImVec2 size, bool enabled = true,
    const LauncherChipStyle& style = {}) {
    const std::string_view raw(label);
    const auto hidden = raw.find("##");
    const auto visible = hidden == raw.npos ? raw : raw.substr(0, hidden);
    const std::string caption = Ellipsize(visible, (size.x > 0.0f ? size.x : 4096.0f) - Scale(16.0f));
    const ImVec2 text_size = ImGui::CalcTextSize(caption.c_str());
    if (size.x <= 0.0f) size.x = text_size.x + Scale(30.0f);
    if (size.y <= 0.0f) size.y = ImGui::GetFrameHeight();
    const ImVec2 min = ImGui::GetCursorScreenPos();
    const ImVec2 max(min.x + size.x, min.y + size.y);
    ImGui::BeginDisabled(!enabled);
    const bool pressed = ImGui::InvisibleButton(label, size, ImGuiButtonFlags_EnableNav);
    ImGui::EndDisabled();
    const bool hovered = ImGui::IsItemHovered(ImGuiHoveredFlags_AllowWhenDisabled);
    if (hovered && enabled) ImGui::SetMouseCursor(ImGuiMouseCursor_Hand);
    glass::SurfaceOptions surface;
    surface.variant = glass::Variant::Regular;
    surface.rounding = size.y * 0.5f;
    surface.scale = g_launcher_dpi_scale;
    surface.shadow = false;
    surface.minimum_alpha = enabled ? 0.82f : 0.56f;
    float strength = style.tint_strength >= 0.0f ? style.tint_strength
        : (LauncherSurfaceIsLight() ? 0.24f : 0.20f);
    if (ImGui::IsItemActive()) strength += 0.16f;
    else if (hovered && enabled) strength += 0.10f;
    if (!enabled) strength *= 0.55f;
    surface.tint_strength = strength;
    if (style.tint.w > 0.0f) surface.tint = style.tint;
    auto* draw = ImGui::GetWindowDrawList();
    glass::DrawSurface(draw, min, max, surface);
    if (!caption.empty()) {
        const ImVec4 ink = style.ink.w > 0.0f ? style.ink : LauncherInk();
        const ImVec4 colour = enabled ? ink : ImVec4(ink.x, ink.y, ink.z, ink.w * 0.45f);
        draw->AddText(ImVec2(min.x + (size.x - text_size.x) * 0.5f,
            min.y + (size.y - text_size.y) * 0.5f), ImGui::GetColorU32(colour), caption.c_str());
    }
    return pressed && enabled;
}

bool IconButton(const char* id, char32_t glyph, const char* tooltip, bool enabled = true) {
    ImGui::PushID(id);
    const float extent = ButtonHeight(38.0f);
    const bool pressed = LauncherChip("##icon", {extent, extent}, enabled);
    const auto origin = ImGui::GetItemRectMin();
    const auto ink_center = glass::GlyphInkCenter(ImGui::GetFont(), ImGui::GetFontSize(), Glyph(glyph));
    auto ink = LauncherInk();
    if (!enabled) ink.w *= 0.45f;
    ImGui::GetWindowDrawList()->AddText(
        ImVec2(std::round(origin.x + extent * 0.5f - ink_center.x),
               std::round(origin.y + extent * 0.5f - ink_center.y)),
        ImGui::GetColorU32(ink), Glyph(glyph));
    Tooltip(tooltip);
    ImGui::PopID();
    return pressed;
}

float CommandButtonWidth(char32_t glyph, const char* label) {
    const std::string text = std::string(Glyph(glyph)) + "  " + label;
    const float pixels = ImGui::CalcTextSize(text.c_str()).x +
        ImGui::GetStyle().FramePadding.x * 2.0f;
    const float scale = g_launcher_dpi_scale > 0.0f ? g_launcher_dpi_scale : 1.0f;
    return std::ceil(pixels / scale) + 6.0f;
}

bool CommandButton(const char* id, char32_t glyph, const char* label,
    bool primary, bool enabled, ImVec2 size = {}) {
    const std::string text = std::string(Glyph(glyph)) + "  " + label + "##command";
    LauncherChipStyle style;
    if (primary) {
        style.tint = ThemeColor(PlatformUiTheme().accent);
        style.tint.w = 1.0f;
        style.tint_strength = 0.86f;
        style.ink = ThemeColor(PlatformUiTheme().inverse_text);
    }
    ImGui::PushID(id);
    const bool pressed = LauncherChip(text.c_str(),
        {size.x > 0.0f ? Scale(size.x) : 0.0f, ButtonHeight(size.y > 0.0f ? size.y : 38.0f)},
        enabled, style);
    ImGui::PopID();
    return pressed;
}

std::optional<std::filesystem::path> ChooseDirectory(
    HWND owner, const std::filesystem::path& current, const std::wstring& title) {
    ComPtr<IFileOpenDialog> dialog;
    if (FAILED(CoCreateInstance(CLSID_FileOpenDialog, nullptr, CLSCTX_INPROC_SERVER, IID_PPV_ARGS(&dialog)))) {
        return std::nullopt;
    }
    DWORD options{};
    if (SUCCEEDED(dialog->GetOptions(&options))) {
        dialog->SetOptions(options | FOS_PICKFOLDERS | FOS_FORCEFILESYSTEM | FOS_PATHMUSTEXIST);
    }
    dialog->SetTitle(title.c_str());
    if (!current.empty()) {
        ComPtr<IShellItem> folder;
        if (SUCCEEDED(SHCreateItemFromParsingName(current.c_str(), nullptr, IID_PPV_ARGS(&folder)))) {
            dialog->SetFolder(folder.Get());
        }
    }
    if (FAILED(dialog->Show(owner))) return std::nullopt;
    ComPtr<IShellItem> selected;
    if (FAILED(dialog->GetResult(&selected))) return std::nullopt;
    PWSTR raw{};
    if (FAILED(selected->GetDisplayName(SIGDN_FILESYSPATH, &raw)) || raw == nullptr) return std::nullopt;
    std::filesystem::path result(raw);
    CoTaskMemFree(raw);
    return result;
}

std::optional<std::filesystem::path> ChooseFile(
    HWND owner, const std::filesystem::path& current, const std::wstring& title,
    const wchar_t* filter_label, const wchar_t* filter_spec) {
    ComPtr<IFileOpenDialog> dialog;
    if (FAILED(CoCreateInstance(CLSID_FileOpenDialog, nullptr, CLSCTX_INPROC_SERVER, IID_PPV_ARGS(&dialog)))) {
        return std::nullopt;
    }
    DWORD options{};
    if (SUCCEEDED(dialog->GetOptions(&options))) {
        dialog->SetOptions(options | FOS_FORCEFILESYSTEM | FOS_FILEMUSTEXIST | FOS_PATHMUSTEXIST);
    }
    const COMDLG_FILTERSPEC filters[]{{filter_label, filter_spec}};
    dialog->SetFileTypes(1, filters);
    dialog->SetTitle(title.c_str());
    if (!current.empty()) {
        ComPtr<IShellItem> folder;
        if (SUCCEEDED(SHCreateItemFromParsingName(current.parent_path().c_str(), nullptr, IID_PPV_ARGS(&folder)))) {
            dialog->SetFolder(folder.Get());
        }
    }
    if (FAILED(dialog->Show(owner))) return std::nullopt;
    ComPtr<IShellItem> selected;
    if (FAILED(dialog->GetResult(&selected))) return std::nullopt;
    PWSTR raw{};
    if (FAILED(selected->GetDisplayName(SIGDN_FILESYSPATH, &raw)) || raw == nullptr) return std::nullopt;
    std::filesystem::path result(raw);
    CoTaskMemFree(raw);
    return result;
}

void DrawLauncherTitleBar(HWND window, Graphics& graphics, const std::string& title_utf8) {
    SelectLogoMip(graphics);
    const float height = Scale(kCaptionHeight);
    const float button_width = Scale(44.0f);
    const float width = ImGui::GetContentRegionAvail().x;
    const auto origin = ImGui::GetCursorScreenPos();
    auto* draw = ImGui::GetWindowDrawList();
    float title_x = origin.x + Scale(12.0f);
    if (graphics.logo != nullptr) {
        const float mark = Scale(48.0f);
        const float y = origin.y + (height - mark) * 0.5f + Scale(3.0f);
        draw->AddImage(static_cast<ImTextureID>(reinterpret_cast<std::uintptr_t>(graphics.logo.Get())),
            {title_x, y}, {title_x + mark, y + mark});
        title_x += mark + Scale(12.0f);
    }
    draw->AddText(ImGui::GetFont(), Scale(28.0f),
        {title_x, origin.y + (height - Scale(28.0f)) * 0.5f + Scale(3.0f)},
        ImGui::ColorConvertFloat4ToU32(ThemeColor(PlatformUiTheme().text)), title_utf8.c_str());
    ImGui::PushStyleVar(ImGuiStyleVar_ItemSpacing, {0.0f, 0.0f});
    ImGui::InvisibleButton("##launcher-drag", {(std::max)(1.0f, width - button_width * 2.0f - Scale(10.0f)), height});
    static bool drag_active{};
    static POINT drag_cursor{}, drag_window{};
    if (window != nullptr && ImGui::IsItemHovered() && ImGui::IsMouseDoubleClicked(0)) {
        ShowWindow(window, IsZoomed(window) ? SW_RESTORE : SW_MAXIMIZE);
        drag_active = false;
    } else if (window != nullptr && ImGui::IsItemActivated() && !IsZoomed(window)) {
        RECT rectangle{};
        drag_active = GetCursorPos(&drag_cursor) && GetWindowRect(window, &rectangle);
        if (drag_active) drag_window = {rectangle.left, rectangle.top};
    }
    if (drag_active && ImGui::IsItemActive()) {
        POINT cursor{};
        if (GetCursorPos(&cursor)) {
            SetWindowPos(window, nullptr,
                drag_window.x + cursor.x - drag_cursor.x, drag_window.y + cursor.y - drag_cursor.y,
                0, 0, SWP_NOSIZE | SWP_NOZORDER | SWP_NOACTIVATE);
        }
    }
    if (!ImGui::IsItemActive()) drag_active = false;
    ImGui::SameLine();
    const bool minimize = ImGui::InvisibleButton("##launcher-minimize", {button_width, height});
    auto bounds_min = ImGui::GetItemRectMin(), bounds_max = ImGui::GetItemRectMax();
    auto ink = ImGui::IsItemHovered() ? ImVec4(1.0f, 1.0f, 1.0f, 1.0f) : ThemeColor(PlatformUiTheme().text);
    const ImVec2 minimize_center((bounds_min.x + bounds_max.x) * 0.5f,
        (bounds_min.y + bounds_max.y) * 0.5f);
    draw->AddLine({minimize_center.x - Scale(9.0f), minimize_center.y},
        {minimize_center.x + Scale(9.0f), minimize_center.y}, ImGui::GetColorU32(ink), Scale(2.4f));
    if (minimize && window != nullptr) ShowWindow(window, SW_MINIMIZE);
    ImGui::SameLine();
    const bool close = ImGui::InvisibleButton("##launcher-close", {button_width, height});
    bounds_min = ImGui::GetItemRectMin();
    bounds_max = ImGui::GetItemRectMax();
    ink = ImGui::IsItemHovered() ? ImVec4(1.0f, 1.0f, 1.0f, 1.0f) : ThemeColor(PlatformUiTheme().text);
    const ImVec2 center((bounds_min.x + bounds_max.x) * 0.5f,
        (bounds_min.y + bounds_max.y) * 0.5f);
    const float radius = Scale(9.0f);
    draw->AddLine({center.x - radius, center.y - radius}, {center.x + radius, center.y + radius},
        ImGui::GetColorU32(ink), Scale(2.4f));
    draw->AddLine({center.x - radius, center.y + radius}, {center.x + radius, center.y - radius},
        ImGui::GetColorU32(ink), Scale(2.4f));
    if (close && window != nullptr) PostMessageW(window, WM_CLOSE, 0, 0);
    ImGui::PopStyleVar();
}

void DrawLauncherModes(
    int& selected_tab, LauncherController& controller, const LauncherAppSpec& spec,
    const LauncherSnapshot& snapshot, const Translator& translator) {
    ImGui::PushStyleVar(ImGuiStyleVar_WindowPadding, Scale(16.0f, 9.0f));
    ImGui::BeginChild("LauncherModes", {0.0f, Scale(kModeHeight)},
        ImGuiChildFlags_AlwaysUseWindowPadding, ImGuiWindowFlags_NoBackground | ImGuiWindowFlags_NoScrollbar);
    std::vector<const char*> labels;
    labels.push_back(Text(translator, MessageId::LauncherModeLaunch));
    for (const auto& extra : spec.extra_tabs) labels.push_back(extra.label.c_str());
    labels.push_back(Text(translator, MessageId::LauncherModeSettings));

    glass::SegmentedOptions options;
    options.height = 54.0f;
    options.padding_x = 32.0f;
    options.scale = g_launcher_dpi_scale;
    if (glass::SegmentedControl("launcher-modes", labels, selected_tab, options)) {
        g_launcher_hotkey_capture = false;
    }

    if (spec.clients.size() > 1) {
        ImGui::SameLine(0.0f, Scale(12.0f));
        std::vector<const char*> client_labels;
        int client_idx = 0;
        for (std::size_t i = 0; i < spec.clients.size(); ++i) {
            client_labels.push_back(spec.clients[i].label.c_str());
            if (spec.clients[i].key == snapshot.selected_client) client_idx = static_cast<int>(i);
        }
        glass::SegmentedOptions client_opts;
        client_opts.height = 54.0f;
        client_opts.padding_x = 26.0f;
        client_opts.scale = g_launcher_dpi_scale;
        if (snapshot.busy) client_opts.disabled_mask = (1U << spec.clients.size()) - 1U;
        if (glass::SegmentedControl("launcher-client", client_labels, client_idx, client_opts)) {
            controller.SelectClient(spec.clients[static_cast<std::size_t>(client_idx)].key);
            g_launcher_hotkey_capture = false;
        }
    }

    if (snapshot.update.phase == LauncherUpdatePhase::Available && !snapshot.update.remote_version.empty()) {
        ImGui::SameLine(0.0f, Scale(12.0f));
        ImGui::SetCursorPosY(ImGui::GetCursorPosY() +
            (options.height * g_launcher_dpi_scale - ButtonHeight(38.0f)) * 0.5f);
        LauncherChipStyle style;
        style.tint = ImVec4(1.0f, 0.639f, 0.102f, 1.0f);
        style.tint_strength = 0.86f;
        style.ink = ThemeColor(PlatformUiTheme().inverse_text);
        if (LauncherChip(Format(translator, MessageId::LauncherUpdateAvailable,
                {snapshot.update.remote_version}).c_str(),
                ImVec2(0.0f, ButtonHeight(38.0f)), true, style)) {
            g_update_prompt_requested = true;
        }
    }
    ImGui::EndChild();
    ImGui::PopStyleVar();
}

void DrawReadOnlyPath(const char* id, const std::filesystem::path& path, float trailing_width,
    const Translator& translator) {
    std::string value = path.empty()
        ? std::string(translator.Text(MessageId::LauncherNoDirectorySelected))
        : PathUtf8(path);
    ImGui::SetNextItemWidth((std::max)(
        Scale(120.0f), ImGui::GetContentRegionAvail().x - Scale(trailing_width)));
    ImGui::InputText(id, value.data(), value.size() + 1, ImGuiInputTextFlags_ReadOnly);
}

float StatusRefreshReserve() {
    return ButtonHeight(38.0f) + Scale(16.0f) + Scale(8.0f);
}

bool StatusRefreshButton(
    const char* id, const char* tooltip, const bool enabled,
    const float status_top, const float status_bottom) {
    const float icon_extent = ButtonHeight(38.0f);
    ImGui::SameLine();
    ImGui::SetCursorPosY((status_top + status_bottom - icon_extent) * 0.5f);
    ImGui::SetCursorPosX(ImGui::GetWindowWidth() - icon_extent - Scale(16.0f));
    return IconButton(id, 0xe72c, tooltip, enabled);
}

bool LauncherMessageVisible(const LauncherSnapshot& snapshot) noexcept {
    return snapshot.busy || snapshot.message_kind != MessageKind::Neutral;
}

void DrawProcessOverview(
    LauncherController& controller, const LauncherSnapshot& snapshot, const Translator& translator) {
    ImGui::TextUnformatted(Text(translator, MessageId::LauncherSectionProcesses));
    const float status_top = ImGui::GetItemRectMin().y - ImGui::GetWindowPos().y;
    const DWORD detected_process = snapshot.processes.empty() ? 0 : snapshot.processes.front().process_id;
    const std::string process_id = std::to_string(
        snapshot.attached_process != 0 ? snapshot.attached_process : detected_process);
    const std::string status = LauncherMessageVisible(snapshot)
        ? RenderMessage(translator, snapshot.message)
        : !snapshot.core_available ? std::string(Text(translator, MessageId::LauncherStatusCoreUnavailable))
        : snapshot.processes.empty() ? std::string(Text(translator, MessageId::LauncherStatusNoProcesses))
        : Format(translator, snapshot.attached_process != 0
            ? MessageId::LauncherStatusLaunchAttached : MessageId::LauncherStatusProcessFound, {process_id});
    const auto ink = snapshot.message_kind == MessageKind::Error ? ThemeColor(PlatformUiTheme().danger)
        : snapshot.message_kind == MessageKind::Success ? ThemeColor(PlatformUiTheme().success)
        : LauncherMutedInk();
    ImGui::PushTextWrapPos(ImGui::GetWindowWidth() - StatusRefreshReserve());
    ImGui::TextColored(ink, "%s", status.c_str());
    ImGui::PopTextWrapPos();
    const float status_bottom = ImGui::GetItemRectMax().y - ImGui::GetWindowPos().y;
    if (StatusRefreshButton("refresh-processes", Text(translator, MessageId::LauncherProcessRefresh),
            !snapshot.busy, status_top, status_bottom)) {
        controller.RefreshProcesses();
    }
}

void DrawLaunchMode(
    HWND window, Graphics& graphics, LauncherController& controller, const LauncherAppSpec& spec,
    const LauncherSnapshot& snapshot, const Translator& translator,
    const std::filesystem::path& runtime_root, const std::filesystem::path& payload_root) {
    static int selected_launch_mode = 0;
    const LauncherTabContext tab_ctx{
        .window = window,
        .device = graphics.device.Get(),
        .context = graphics.context.Get(),
        .translator = &translator,
        .dpi_scale = g_launcher_dpi_scale,
        .busy = snapshot.busy,
        .selected_client = snapshot.selected_client,
        .game_directory = snapshot.game_directory,
        .launcher_executable = snapshot.launcher_executable,
        .runtime_root = runtime_root,
        .payload_root = payload_root,
        .request_redraw = [&graphics] { graphics.redraw_required = true; },
    };

    const auto& client = controller.ActiveClientSpec(snapshot.selected_client);
    if (spec.show_official_launcher_path) {
        ImGui::TextUnformatted(OfficialLauncherDirText(translator));
        DrawReadOnlyPath("##LauncherDirectory", snapshot.launcher_executable.parent_path(), 38.0f, translator);
        ImGui::SameLine();
        if (IconButton("choose-official-launcher", 0xe838, ChooseOfficialLauncherText(translator), !snapshot.busy)) {
            if (const auto selected = ChooseFile(window, snapshot.launcher_executable,
                    Utf8Wide(ChooseOfficialLauncherText(translator)), L"Executable", L"*.exe")) {
                controller.SelectLauncherExecutable(*selected);
            }
        }
        ImGui::Spacing();
    }

    ImGui::TextUnformatted(Text(translator, MessageId::LauncherSectionGameDirectory));
    DrawReadOnlyPath("##GameDirectory", snapshot.game_directory, 38.0f, translator);
    ImGui::SameLine();
    if (IconButton("choose-game-directory", 0xe838,
            Text(translator, MessageId::LauncherChooseGameDirectory), !snapshot.busy)) {
        const std::wstring title = Utf8Wide(Format(translator, MessageId::LauncherDialogGameDirectory,
            {WideUtf8(client.game_executable)}));
        if (const auto selected = ChooseDirectory(window, snapshot.game_directory, title)) {
            controller.SelectGameDirectory(*selected);
        }
    }

    if (spec.show_skip_official_launcher_toggle) {
        ImGui::Spacing();
        ImGui::AlignTextToFramePadding();
        ImGui::TextUnformatted(SkipOfficialLauncherText(translator, spec));
        ImGui::SameLine(ImGui::GetContentRegionMax().x - Scale(80.0f));
        bool skip_official = snapshot.skip_official_launcher;
        ImGui::BeginDisabled(snapshot.busy);
        if (glass::Switch("##skip-official-launcher", &skip_official)) {
            controller.SetSkipOfficialLauncher(skip_official);
        }
        ImGui::EndDisabled();
    }

    if (spec.show_close_after_attach_toggle) {
        ImGui::Spacing();
        ImGui::AlignTextToFramePadding();
        ImGui::TextUnformatted(CloseAfterAttachText(translator));
        ImGui::SameLine(ImGui::GetContentRegionMax().x - Scale(80.0f));
        bool close_after = snapshot.close_after_attach;
        ImGui::BeginDisabled(snapshot.busy);
        if (glass::Switch("##close-after-attach", &close_after)) {
            controller.SetCloseAfterAttach(close_after);
        }
        ImGui::EndDisabled();
    }

    if (spec.show_compatibility_mode_toggle) {
        ImGui::Spacing();
        ImGui::AlignTextToFramePadding();
        ImGui::TextUnformatted(CompatibilityModeText(translator, spec));
        ImGui::SameLine(ImGui::GetContentRegionMax().x - Scale(80.0f));
        bool compat = snapshot.compatibility_mode;
        ImGui::BeginDisabled(snapshot.busy);
        if (glass::Switch("##compatibility-mode", &compat)) {
            controller.SetCompatibilityMode(compat);
        }
        ImGui::EndDisabled();
    }

    ImGui::Spacing();
    ImGui::Separator();
    ImGui::Spacing();

    if (!spec.extra_launch_modes.empty()) {
        std::vector<const char*> mode_labels;
        mode_labels.push_back(PrimaryLaunchModeText(translator, spec));
        for (const auto& m : spec.extra_launch_modes) mode_labels.push_back(m.label.c_str());
        glass::SegmentedOptions seg;
        seg.height = 54.0f;
        seg.padding_x = 38.0f;
        seg.scale = g_launcher_dpi_scale;
        if (snapshot.busy) seg.disabled_mask = (1U << mode_labels.size()) - 1U;
        if (selected_launch_mode >= static_cast<int>(mode_labels.size())) selected_launch_mode = 0;
        static_cast<void>(glass::SegmentedControl("launch-mode", mode_labels, selected_launch_mode, seg));
        ImGui::Spacing();
    } else {
        selected_launch_mode = 0;
    }

    if (ImGui::BeginChild("LaunchModeContent", {0.0f, 0.0f}, ImGuiChildFlags_None, ImGuiWindowFlags_NoBackground)) {
        if (selected_launch_mode > 0) {
            const auto& extra = spec.extra_launch_modes[static_cast<std::size_t>(selected_launch_mode - 1)];
            if (extra.draw) extra.draw(tab_ctx);
        } else {
            DrawProcessOverview(controller, snapshot, translator);

            // Bottom command row matching main launcher pixel geometry.
            const bool open_launcher_only = client.require_launcher_approval && snapshot.game_directory.empty();
            const bool direct_launch = (!spec.show_official_launcher_path || snapshot.skip_official_launcher) &&
                !open_launcher_only;
            const bool launch_path_available = direct_launch
                ? !snapshot.game_directory.empty() : !snapshot.launcher_executable.empty();
            const bool has_attachable = std::any_of(snapshot.processes.begin(), snapshot.processes.end(),
                [](const auto& p) { return p.Compatible(); });
            const bool can_inject = !snapshot.busy && snapshot.core_available && has_attachable;
            const bool can_launch = !snapshot.busy && launch_path_available &&
                (open_launcher_only || (snapshot.core_available &&
                    (!spec.show_inject_running_button || snapshot.processes.empty())));

            const char* launch_label = open_launcher_only
                ? OpenOfficialLauncherText(translator, spec)
                : Text(translator, MessageId::LauncherLaunchAttach);
            const float launch_width = (std::max)(240.0f, CommandButtonWidth(0xe768, launch_label));
            const char* inject_label = InjectRunningActionText(translator);
            const float inject_width = spec.show_inject_running_button
                ? (std::max)(200.0f, CommandButtonWidth(0xe8e5, inject_label))
                : 0.0f;
            const char* official_label = OpenOfficialLauncherText(translator, spec);
            const float official_width = spec.show_open_official_launcher_button
                ? (std::max)(180.0f, CommandButtonWidth(0xe8b7, official_label))
                : 0.0f;
            const float gap_inject = spec.show_inject_running_button ? 12.0f : 0.0f;
            const float gap_official = spec.show_open_official_launcher_button ? 12.0f : 0.0f;

            const float row_y = (std::max)(ImGui::GetCursorPosY() + Scale(20.0f),
                ImGui::GetWindowHeight() - Scale(kLaunchActionRowBottom));
            if (spec.draw_launch_footer_left) {
                ImGui::SetCursorPosY(row_y);
                spec.draw_launch_footer_left(tab_ctx);
            }
            ImGui::SetCursorPosY(row_y);
            ImGui::SetCursorPosX((std::max)(ImGui::GetCursorPosX(),
                ImGui::GetWindowWidth() - Scale(official_width + gap_official + inject_width + gap_inject + launch_width) - Scale(16.0f)));
            if (spec.show_open_official_launcher_button) {
                const bool can_open_official = !snapshot.busy && !snapshot.launcher_executable.empty() &&
                    (!client.require_launcher_approval || snapshot.launcher_executable_approved);
                if (CommandButton("open-official-launcher", 0xe8b7, official_label, false, can_open_official,
                        {official_width, kLaunchActionRowHeight})) {
                    controller.OpenOfficialLauncher();
                }
                ImGui::SameLine(0.0f, Scale(12.0f));
            }
            if (spec.show_inject_running_button) {
                if (CommandButton("inject-running-process", 0xe8e5, inject_label, false, can_inject,
                        {inject_width, kLaunchActionRowHeight})) {
                    controller.InjectIntoRunning();
                }
                ImGui::SameLine(0.0f, Scale(12.0f));
            }
            if (CommandButton("launch-attach-core", 0xe768, launch_label, true, can_launch,
                    {launch_width, kLaunchActionRowHeight})) {
                if (!direct_launch && client.require_launcher_approval && !snapshot.launcher_executable_approved) {
                    if (const auto selected = ChooseFile(window, snapshot.launcher_executable,
                            Utf8Wide(ChooseOfficialLauncherText(translator)), L"Executable", L"*.exe")) {
                        controller.SelectLauncherExecutable(*selected);
                    }
                } else if (open_launcher_only) {
                    controller.OpenOfficialLauncher();
                } else {
                    controller.LaunchAndAttach();
                }
            }
        }
    }
    ImGui::EndChild();
}

void DrawSettingsSection(const Translator& translator, const MessageId title) {
    ImGui::Spacing();
    ImGui::Separator();
    ImGui::Spacing();
    ImGui::TextDisabled("%s", Text(translator, title));
}

void DrawAppearanceSettings(
    LauncherController& controller, const LauncherSnapshot& snapshot, const Translator& translator) {
    ImGui::TextDisabled("%s", AppearanceSectionText(translator));
    ImGui::AlignTextToFramePadding();
    ImGui::TextUnformatted(ThemeSettingText(translator));
    const std::string hub_label = ABC_LAUNCHER_UI_STR(ABC_UI_PALETTE_HUB_TOKEN);
    const std::array labels{
        Text(translator, MessageId::SettingsPaletteNaiwa),
        Text(translator, MessageId::SettingsPaletteMoss),
        Text(translator, MessageId::SettingsPaletteAurora),
        Text(translator, MessageId::SettingsPaletteEmber),
        Text(translator, MessageId::SettingsPalettePaper),
        hub_label.c_str(),
        Text(translator, MessageId::SettingsPaletteCustom),
    };
    const std::array<std::string, 7> themes{
        "naiwa", "moss", "aurora", "ember", "paper", ABC_UI_HUB_PALETTE_ID, "custom"};
    const auto found = std::ranges::find(themes, snapshot.theme);
    int selected = found == themes.end() ? 4 : static_cast<int>(found - themes.begin());
    glass::SegmentedOptions options;
    options.height = 46.0f;
    options.padding_x = 26.0f;
    options.scale = g_launcher_dpi_scale;
    if (snapshot.busy) options.disabled_mask = (1U << themes.size()) - 1U;
    if (glass::SegmentedControl("launcher-theme", labels, selected, options)) {
        controller.SetTheme(themes[static_cast<std::size_t>(selected)]);
    }
    if (snapshot.theme == "custom") {
        auto colors = snapshot.custom_colors;
        bool changed = false;
        const auto color_row = [&](const char* id, MessageId label, PlatformUiColor& color) {
            ImGui::AlignTextToFramePadding();
            ImGui::TextUnformatted(Text(translator, label));
            ImGui::SameLine(ImGui::GetContentRegionMax().x - Scale(230.0f));
            ImGui::SetNextItemWidth(Scale(220.0f));
            std::array channels{color.red, color.green, color.blue};
            if (ImGui::ColorEdit3(id, channels.data())) {
                color = {channels[0], channels[1], channels[2], 1.0f};
                changed = true;
            }
        };
        ImGui::BeginDisabled(snapshot.busy);
        color_row("##custom-accent", MessageId::SettingsCustomAccent, colors.accent);
        color_row("##custom-text", MessageId::SettingsCustomText, colors.text);
        color_row("##custom-surface", MessageId::SettingsCustomWindowBackground, colors.window_background);
        color_row("##custom-child", MessageId::SettingsCustomChildBackground, colors.child_background);
        color_row("##custom-border", MessageId::SettingsCustomBorder, colors.border);
        ImGui::EndDisabled();
        if (changed) controller.SetCustomColors(colors);
    }
}

void DrawBackgroundSettings(
    HWND window, LauncherController& controller, const LauncherSnapshot& snapshot,
    const Translator& translator) {
    const auto layout = snapshot.theme_layout;
    const int mode = layout != nullptr ? static_cast<int>(layout->layout.background.mode)
                                       : (std::max)(0, snapshot.artwork.background_mode);
    const std::string& path = !snapshot.artwork.background.empty()
        ? snapshot.artwork.background
        : (layout != nullptr ? layout->layout.background.path : snapshot.artwork.background);
    ImGui::Spacing();
    ImGui::AlignTextToFramePadding();
    ImGui::TextUnformatted(Text(translator, MessageId::SettingsBackgroundImage));
    const auto label_right = ImGui::GetItemRectMax().x - ImGui::GetWindowPos().x;
    const auto caption = StableLabel(translator, MessageId::SettingsBackgroundOpen, "launcher-background-open");
    const float picker_width = ImGui::CalcTextSize(Text(translator, MessageId::SettingsBackgroundOpen)).x + Scale(32.0f);
    const float mode_width = Scale(160.0f);
    const float controls_width = glass::SwitchSize().x + picker_width + mode_width +
        ImGui::GetStyle().ItemSpacing.x * 2;
    const float left = ImGui::GetContentRegionMax().x - controls_width - Scale(10.0f);
    if (left > label_right + Scale(20.0f)) ImGui::SameLine(left);
    else ImGui::SetCursorPosX((std::max)(ImGui::GetCursorPosX(), left));
    ImGui::BeginDisabled(snapshot.busy);
    bool enabled = mode != 0;
    if (glass::Switch("##launcher-background-enabled", &enabled)) {
        controller.SetBackground(path, enabled ? (std::max)(mode, 2) : 0);
    }
    ImGui::SameLine();
    if (LauncherChip(caption.c_str(), {picker_width, ButtonHeight(38.0f)})) {
        if (const auto selected = ChooseFile(window, {},
                Utf8Wide(translator.Text(MessageId::SettingsBackgroundOpen)),
                L"Images", L"*.png;*.jpg;*.jpeg;*.bmp;*.webp")) {
            controller.ImportBackground(*selected);
        }
    }
    ImGui::SameLine();
    ImGui::SetNextItemWidth(mode_width);
    const std::array modes{
        Text(translator, MessageId::SettingsBackgroundModeCenter),
        Text(translator, MessageId::SettingsBackgroundModeCrop),
        Text(translator, MessageId::SettingsBackgroundModeStretch),
    };
    int selected = std::clamp(mode, 1, 3) - 1;
    if (glass::BeginCombo("##launcher-background-mode", modes[static_cast<std::size_t>(selected)])) {
        for (int i = 0; i < static_cast<int>(modes.size()); ++i) {
            if (ImGui::Selectable(modes[static_cast<std::size_t>(i)], selected == i)) {
                controller.SetBackground(path, i + 1);
            }
        }
        ImGui::EndCombo();
    }
    ImGui::EndDisabled();

    static std::optional<int> held_visibility;
    static bool committed{true};
    static std::uint64_t committed_revision{};
    const auto revision = layout != nullptr ? layout->revision : 0;
    if (held_visibility && committed && (committed_revision != revision ||
            (!snapshot.busy && snapshot.message_kind == MessageKind::Error))) {
        held_visibility.reset();
    }
    const float applied_opacity = layout != nullptr ? layout->layout.surface_opacity
                                                    : std::clamp(snapshot.artwork.surface_opacity, 0.0f, 1.0f);
    int visibility = held_visibility.value_or(
        static_cast<int>(std::lround((1.0f - applied_opacity) * 100.0f)));
    ImGui::AlignTextToFramePadding();
    ImGui::TextUnformatted(Text(translator, MessageId::SettingsBackgroundVisibility));
    const auto visibility_right = ImGui::GetItemRectMax().x - ImGui::GetWindowPos().x;
    if (left > visibility_right + Scale(20.0f)) ImGui::SameLine(left);
    else ImGui::SetCursorPosX((std::max)(ImGui::GetCursorPosX(), left));
    ImGui::BeginChild("BackgroundVisibilityControl", {controls_width, ImGui::GetFrameHeight()},
        ImGuiChildFlags_NavFlattened, ImGuiWindowFlags_NoBackground | ImGuiWindowFlags_NoScrollbar);
    ImGui::SetNextItemWidth(controls_width);
    ImGui::BeginDisabled(snapshot.busy);
    if (glass::SliderInt("##launcher-background-visible", &visibility, 0, 100, "%d%%")) {
        held_visibility = visibility;
        committed = false;
    }
    if (!committed && held_visibility && !ImGui::IsItemActive() && !ImGui::IsMouseDown(ImGuiMouseButton_Left)) {
        controller.SetSurfaceOpacity(1.0f - static_cast<float>(*held_visibility) / 100.0f);
        committed_revision = revision;
        committed = true;
    }
    ImGui::EndDisabled();
    ImGui::EndChild();
}

void DrawLanguageSettings(
    LauncherController& controller, const LauncherSnapshot& snapshot, const Translator& translator) {
    DrawSettingsSection(translator, MessageId::LauncherSectionLanguage);
    ImGui::AlignTextToFramePadding();
    ImGui::TextUnformatted(LanguageSettingText(translator));
#if ABC_I18N_ENABLE_ZH_TW
    constexpr std::array languages{
        LanguagePreference::Auto, LanguagePreference::ZhCn,
        LanguagePreference::ZhTw, LanguagePreference::EnUs};
    const std::array labels{
        Text(translator, MessageId::SettingsAutomatic),
        Text(translator, MessageId::SettingsSimplifiedChinese),
        Text(translator, MessageId::SettingsTraditionalChinese),
        Text(translator, MessageId::SettingsEnglish)};
#else
    constexpr std::array languages{
        LanguagePreference::Auto, LanguagePreference::ZhCn, LanguagePreference::EnUs};
    const std::array labels{
        Text(translator, MessageId::SettingsAutomatic),
        Text(translator, MessageId::SettingsSimplifiedChinese),
        Text(translator, MessageId::SettingsEnglish)};
#endif
    const auto preference = ParseLanguagePreference(snapshot.language).preference;
    const auto found = std::ranges::find(languages, preference);
    int selected = found == languages.end() ? 0 : static_cast<int>(found - languages.begin());
    glass::SegmentedOptions options;
    options.height = 46.0f;
    options.padding_x = 26.0f;
    options.scale = g_launcher_dpi_scale;
    if (snapshot.busy) options.disabled_mask = (1U << languages.size()) - 1U;
    if (glass::SegmentedControl("launcher-language", labels, selected, options)) {
        controller.SetLanguage(languages[static_cast<std::size_t>(selected)]);
    }
}

void DrawPerformanceSettings(
    LauncherController& controller, const LauncherAppSpec& spec,
    const LauncherSnapshot& snapshot, const Translator& translator) {
    DrawSettingsSection(translator, MessageId::LauncherSectionPerformance);
    ImGui::AlignTextToFramePadding();
    ImGui::TextUnformatted(Text(translator, MessageId::LauncherSettingFrameRateLimit));
    ImGui::SameLine(ImGui::GetContentRegionMax().x - Scale(210.0f));
    ImGui::SetNextItemWidth(Scale(200.0f));
    const auto preview = std::to_string(snapshot.frame_rate_limit) + " FPS";
    ImGui::BeginDisabled(snapshot.busy);
    if (glass::BeginCombo("##launcher-frame-rate", preview.c_str())) {
        const auto draw_option = [&](int rate) {
            const auto label = std::to_string(rate) + " FPS";
            const bool selected = rate == snapshot.frame_rate_limit;
            if (ImGui::Selectable(label.c_str(), selected)) controller.SetFrameRateLimit(rate);
            if (selected) ImGui::SetItemDefaultFocus();
        };
        if (!spec.frame_rate_presets.empty()) {
            for (const int rate : spec.frame_rate_presets) draw_option(rate);
        } else {
            for (const int rate : kLauncherFrameRates) draw_option(rate);
        }
        ImGui::EndCombo();
    }
    ImGui::EndDisabled();
}

void DrawStartupSettings(const LauncherSnapshot& snapshot, const Translator& translator) {
    DrawSettingsSection(translator, MessageId::LauncherSectionSettings);
    ImGui::AlignTextToFramePadding();
    ImGui::TextUnformatted(Text(translator, MessageId::LauncherSettingMenuToggle));
    ImGui::SameLine(ImGui::GetContentRegionMax().x - Scale(190.0f));
    const auto label = (g_launcher_hotkey_capture
        ? std::string(Text(translator, MessageId::LauncherSettingPressKey))
        : VirtualKeyName(snapshot.toggle_key)) + "###menu-toggle-binding";
    if (LauncherChip(label.c_str(), Scale(180.0f, 38.0f), !snapshot.busy)) BeginLauncherHotkeyCapture();
    if (g_launcher_hotkey_capture) {
        ImGui::TextColored(LauncherMutedInk(), "%s", Text(translator, MessageId::LauncherSettingEscapeHint));
    }
}

void DrawUpdateSettings(
    LauncherController& controller, const LauncherAppSpec& spec,
    const LauncherSnapshot& snapshot, const Translator& translator) {
    if (!spec.enable_release_updates) return;
    const LauncherUpdateStatus& update = snapshot.update;
    DrawSettingsSection(translator, MessageId::LauncherSectionUpdates);
    ImGui::AlignTextToFramePadding();
    ImGui::TextUnformatted(Text(translator, MessageId::LauncherSettingAutoUpdate));
    ImGui::SameLine(ImGui::GetContentRegionMax().x - Scale(80.0f));
    bool auto_check = update.auto_check;
    if (glass::Switch("##launcher-auto-update", &auto_check)) {
        controller.SetAutoCheckUpdates(auto_check);
    }
    ImGui::TextDisabled("%s", Format(translator, MessageId::LauncherUpdateCurrent,
        {abi::kSDK_VERSION_STRING}).c_str());
    const bool busy = snapshot.busy || update.Busy();
    if (LauncherChip(Text(translator, update.phase == LauncherUpdatePhase::Checking
            ? MessageId::LauncherUpdateChecking : MessageId::LauncherUpdateCheck), {}, !busy)) {
        controller.CheckForUpdates();
    }
    if (update.CanInstall()) {
        ImGui::SameLine();
        if (LauncherChip(Format(translator, MessageId::LauncherUpdateInstall,
                {update.remote_version}).c_str(), {}, !busy)) {
            controller.InstallUpdate();
        }
    }
    if (!spec.repository_url.empty()) {
        ImGui::SameLine();
        if (LauncherChip(Text(translator, MessageId::LauncherUpdateOpenPage), {})) {
            OpenExternalUrl(update.page_url.empty()
                ? (spec.repository_url + "/releases") : update.page_url);
        }
    }
}

void DrawAboutSettings(const LauncherAppSpec& spec, const Translator& translator) {
    if (spec.repository_url.empty() && spec.discord_url.empty()) return;
    DrawSettingsSection(translator, MessageId::LauncherSectionAbout);
    bool first = true;
    if (!spec.repository_url.empty()) {
        first = false;
        if (LauncherChip(Text(translator, MessageId::LauncherAboutGithub), {})) {
            OpenExternalUrl(spec.repository_url);
        }
    }
    if (!spec.discord_url.empty()) {
        if (!first) ImGui::SameLine();
        if (LauncherChip(Text(translator, MessageId::LauncherAboutDiscord), {})) {
            OpenExternalUrl(spec.discord_url);
        }
    }
}

void DrawSettingsMode(
    HWND window, Graphics& graphics, LauncherController& controller, const LauncherAppSpec& spec,
    const LauncherSnapshot& snapshot, const Translator& translator,
    const std::filesystem::path& runtime_root, const std::filesystem::path& payload_root) {
    ImGui::BeginChild("SettingsPage", {0.0f, 0.0f}, ImGuiChildFlags_None, ImGuiWindowFlags_None);
    DrawAppearanceSettings(controller, snapshot, translator);
    DrawBackgroundSettings(window, controller, snapshot, translator);
    if (!snapshot.settings_error.empty()) {
        ImGui::PushTextWrapPos();
        ImGui::TextColored(ThemeColor(PlatformUiTheme().danger), "%s: %s",
            Text(translator, MessageId::SettingsSaveFailed), snapshot.settings_error.c_str());
        ImGui::PopTextWrapPos();
    }
    DrawLanguageSettings(controller, snapshot, translator);
    DrawPerformanceSettings(controller, spec, snapshot, translator);
    DrawStartupSettings(snapshot, translator);
    DrawUpdateSettings(controller, spec, snapshot, translator);
    if (spec.draw_settings_footer) {
        LauncherTabContext tab_ctx{
            .window = window,
            .device = graphics.device.Get(),
            .context = graphics.context.Get(),
            .translator = &translator,
            .dpi_scale = g_launcher_dpi_scale,
            .busy = snapshot.busy,
            .selected_client = snapshot.selected_client,
            .game_directory = snapshot.game_directory,
            .launcher_executable = snapshot.launcher_executable,
            .runtime_root = runtime_root,
            .payload_root = payload_root,
            .request_redraw = [&graphics] { graphics.redraw_required = true; },
        };
        spec.draw_settings_footer(tab_ctx);
    }
    DrawAboutSettings(spec, translator);
    ImGui::EndChild();
}

void LauncherDrawEmphasis(const std::string& text) {
    ImGui::TextUnformatted(text.c_str());
    if (ImGui::GetItemRectSize().y > ImGui::GetTextLineHeight() * 1.6f) return;
    const ImVec2 origin = ImGui::GetItemRectMin();
    ImGui::GetWindowDrawList()->AddText(ImGui::GetFont(), ImGui::GetFontSize(),
        ImVec2(origin.x + (std::max)(0.5f, Scale(0.5f)), origin.y),
        ImGui::GetColorU32(ImGuiCol_Text), text.c_str());
}

void LauncherDrawNoticeRuns(const std::vector<NoticeRun>& runs) {
    const auto& theme = PlatformUiTheme();
    ImGui::PushTextWrapPos();
    for (std::size_t index = 0; index < runs.size(); ++index) {
        if (index > 0) ImGui::SameLine(0.0f, 0.0f);
        const NoticeRun& run = runs[index];
        switch (run.style) {
        case NoticeRunStyle::Text:
            ImGui::TextUnformatted(run.text.c_str());
            break;
        case NoticeRunStyle::Emphasis:
            LauncherDrawEmphasis(run.text);
            break;
        case NoticeRunStyle::Code:
            ImGui::TextColored(LauncherMutedInk(), "%s", run.text.c_str());
            break;
        case NoticeRunStyle::Link:
            ImGui::TextColored(ThemeColor(theme.accent), "%s", run.text.c_str());
            if (ImGui::IsItemHovered()) {
                ImGui::SetMouseCursor(ImGuiMouseCursor_Hand);
                ImGui::SetTooltip("%s", run.url.c_str());
            }
            if (ImGui::IsItemClicked(ImGuiMouseButton_Left) && !run.url.empty()) {
                OpenExternalUrl(run.url);
            }
            break;
        }
    }
    ImGui::PopTextWrapPos();
}

void LauncherDrawHeading(const std::vector<NoticeRun>& runs, const bool muted) {
    std::string text;
    for (const NoticeRun& run : runs) text += run.text;
    if (text.empty()) return;
    ImFont* const font = ImGui::GetFont();
    const float size = ImGui::GetFontSize() * 1.18f;
    const ImVec2 measured = font->CalcTextSizeA(size, FLT_MAX, 0.0f, text.c_str());
    const ImVec4 ink = muted ? LauncherMutedInk() : LauncherInk();
    if (measured.x > ImGui::GetContentRegionAvail().x) {
        ImGui::TextWrapped("%s", text.c_str());
        return;
    }
    const ImVec2 origin = ImGui::GetCursorScreenPos();
    ImDrawList* const draw = ImGui::GetWindowDrawList();
    const ImU32 color = ImGui::GetColorU32(ink);
    const float bold = (std::max)(0.6f, Scale(0.6f));
    draw->AddText(font, size, origin, color, text.c_str());
    draw->AddText(font, size, ImVec2(origin.x + bold, origin.y), color, text.c_str());
    ImGui::Dummy(measured);
}

void LauncherDrawReleaseNotes(const NoticeDocument& document) {
    for (std::size_t index = 0; index < document.blocks.size(); ++index) {
        const NoticeBlock& block = document.blocks[index];
        switch (block.kind) {
        case NoticeBlockKind::Heading:
        case NoticeBlockKind::Subheading:
            LauncherDrawHeading(block.runs, index == 0);
            ImGui::Spacing();
            break;
        case NoticeBlockKind::Paragraph:
            LauncherDrawNoticeRuns(block.runs);
            ImGui::Spacing();
            break;
        case NoticeBlockKind::Bullet:
            ImGui::Bullet();
            ImGui::SameLine();
            LauncherDrawNoticeRuns(block.runs);
            ImGui::Spacing();
            break;
        case NoticeBlockKind::Numbered:
            ImGui::TextUnformatted(block.marker.c_str());
            ImGui::SameLine();
            LauncherDrawNoticeRuns(block.runs);
            ImGui::Spacing();
            break;
        case NoticeBlockKind::Separator:
            ImGui::Separator();
            break;
        }
    }
}

std::string LauncherNotesMarkdown(const std::string& notes) {
    std::string cleaned;
    cleaned.reserve(notes.size());
    for (std::size_t index = 0; index < notes.size(); ++index) {
        // Strip git-cliff single-asterisk scope italics "*(scope)*" without destroying globs like "*.dll".
        if (notes[index] == '*' && index + 1 < notes.size() && notes[index + 1] == '(') {
            const auto close = notes.find(")*", index + 2);
            const auto newline = notes.find('\n', index + 2);
            if (close != std::string::npos && (newline == std::string::npos || close < newline)) {
                cleaned.append(notes, index + 1, close - index);
                index = close + 1;
                continue;
            }
        }
        cleaned.push_back(notes[index]);
    }
    return cleaned;
}

const NoticeDocument* LauncherReleaseNotes(const std::string& version, const std::string& notes) {
    static std::string cached_version;
    static std::string cached_notes;
    static NoticeDocument document;
    if (version != cached_version || notes != cached_notes) {
        document = ParseNoticeMarkdown(LauncherNotesMarkdown(notes), 0);
        cached_version = version;
        cached_notes = notes;
    }
    return &document;
}

void DrawUpdatePrompt(
    LauncherController& controller, const LauncherAppSpec& spec,
    const LauncherSnapshot& snapshot, const Translator& translator) {
    if (!spec.enable_release_updates) return;
    const LauncherUpdateStatus& update = snapshot.update;
    static std::string prompted_version;
    const bool asked = std::exchange(g_update_prompt_requested, false);
    const char* const popup_id = "##update-available";
    if (update.phase == LauncherUpdatePhase::Available && !update.remote_version.empty() &&
        (asked || (update.skipped_version != update.remote_version &&
            prompted_version != update.remote_version))) {
        prompted_version = update.remote_version;
        ImGui::OpenPopup(popup_id);
    }
    const ImGuiStyle& dialog_style = ImGui::GetStyle();
    ImGui::PushStyleVar(ImGuiStyleVar_WindowPadding, {dialog_style.FramePadding.x, Scale(2.0f)});
    const ImVec2 canvas_min = ImGui::GetWindowPos();
    const ImVec2 canvas_size = ImGui::GetWindowSize();
    ImGui::SetNextWindowPos(
        {canvas_min.x + canvas_size.x * 0.5f, canvas_min.y + canvas_size.y * 0.5f},
        ImGuiCond_Always, {0.5f, 0.5f});
    if (!ImGui::BeginPopupModal(popup_id, nullptr,
            ImGuiWindowFlags_AlwaysAutoResize | ImGuiWindowFlags_NoMove | ImGuiWindowFlags_NoResize)) {
        ImGui::PopStyleVar();
        return;
    }
    const std::string title = Format(translator, MessageId::LauncherUpdateAvailable, {update.remote_version});
    {
        const ImVec2 origin = ImGui::GetWindowPos();
        const ImVec2 corner(origin.x + ImGui::GetWindowSize().x,
            origin.y + ImGui::GetFontSize() + dialog_style.FramePadding.y * 2.0f);
        auto* draw = ImGui::GetWindowDrawList();
        draw->PushClipRect(origin, corner, false);
        draw->AddText(ImGui::GetFont(), ImGui::GetFontSize(),
            {origin.x + dialog_style.FramePadding.x, origin.y + dialog_style.FramePadding.y + Scale(4.0f)},
            ImGui::GetColorU32(LauncherInk()), title.c_str());
        draw->PopClipRect();
    }
    ImGui::TextDisabled("%s", Format(translator, MessageId::LauncherUpdateCurrent,
        {abi::kSDK_VERSION_STRING}).c_str());
    ImGui::Spacing();
    if (!update.notes.empty()) {
        const float pane_width = Scale(760.0f);
        const float pane_height = Scale(380.0f);
        const ImVec2 pane_min = ImGui::GetCursorScreenPos();
        const ImVec2 pane_max(pane_min.x + pane_width, pane_min.y + pane_height);
        const auto& theme = PlatformUiTheme();
        auto* draw = ImGui::GetWindowDrawList();
        auto bg = ThemeColor(theme.child_background);
        bg.w = 0.72f;
        auto border = ThemeColor(theme.border);
        border.w = 0.55f;
        draw->AddRectFilled(pane_min, pane_max, ImGui::GetColorU32(bg), Scale(12.0f));
        draw->AddRect(pane_min, pane_max, ImGui::GetColorU32(border), Scale(12.0f), ImDrawFlags_None, Scale(1.0f));
        ImGui::PushStyleColor(ImGuiCol_ChildBg, {0.0f, 0.0f, 0.0f, 0.0f});
        ImGui::PushStyleVar(ImGuiStyleVar_WindowPadding, Scale(18.0f, 14.0f));
        ImGui::BeginChild("##update-notes", {pane_width, pane_height},
            ImGuiChildFlags_AlwaysUseWindowPadding, ImGuiWindowFlags_None);
        LauncherDrawReleaseNotes(*LauncherReleaseNotes(update.remote_version, update.notes));
        ImGui::EndChild();
        ImGui::PopStyleVar();
        ImGui::PopStyleColor();
        ImGui::Spacing();
    }
    const bool busy = snapshot.busy || update.Busy();
    const float row_height = ButtonHeight(44.0f);
    const char* skip_label = Text(translator, MessageId::LauncherUpdateSkip);
    const std::string install_label = Format(translator, MessageId::LauncherUpdateInstall, {update.remote_version});
    const float skip_w = ImGui::CalcTextSize(skip_label).x + Scale(30.0f);
    const float install_w = CommandButtonWidth(0xe8b7, install_label.c_str());
    const float pair_w = skip_w + Scale(install_w) + Scale(16.0f);
    ImGui::SetCursorPosX(ImGui::GetCursorPosX() +
        (std::max)(0.0f, (ImGui::GetContentRegionAvail().x - pair_w) * 0.5f));
    if (LauncherChip(skip_label, {skip_w, row_height}, !busy)) {
        controller.SkipUpdateVersion(update.remote_version);
        ImGui::CloseCurrentPopup();
    }
    ImGui::SameLine(0.0f, Scale(16.0f));
    if (CommandButton("update-install", 0xe8b7, install_label.c_str(), true, !busy && update.CanInstall(),
            {install_w, 44.0f})) {
        controller.InstallUpdate();
    }
    if (!update.extra_links.empty()) {
        float total_w = 0.0f;
        for (std::size_t i = 0; i < update.extra_links.size(); ++i) {
            if (i != 0) total_w += Scale(8.0f);
            total_w += ImGui::CalcTextSize(update.extra_links[i].label.c_str()).x + Scale(30.0f);
        }
        ImGui::SetCursorPosX(ImGui::GetCursorPosX() +
            (std::max)(0.0f, (ImGui::GetContentRegionAvail().x - total_w) * 0.5f));
        for (std::size_t i = 0; i < update.extra_links.size(); ++i) {
            if (i != 0) ImGui::SameLine(0.0f, Scale(8.0f));
            const auto& link = update.extra_links[i];
            const float w = ImGui::CalcTextSize(link.label.c_str()).x + Scale(30.0f);
            if (LauncherChip(link.label.c_str(), {w, row_height}, !link.url.empty())) {
                OpenExternalUrl(link.url);
            }
        }
    }
    ImGui::Dummy({0.0f, Scale(8.0f)});
    ImGui::EndPopup();
    ImGui::PopStyleVar();
}

void DrawLauncherFrame(
    HWND window, Graphics& graphics, LauncherController& controller, const LauncherAppSpec& spec,
    const std::string& title_utf8, const LauncherSnapshot& snapshot, int& selected_tab,
    const Translator& translator, const std::filesystem::path& runtime_root,
    const std::filesystem::path& payload_root) {
    if (!snapshot.busy) {
        if (const auto captured = CaptureLauncherHotkey()) controller.SetToggleKey(*captured);
    }
    const auto wanted_palette = ParsePlatformUiPalette(snapshot.theme);
    if (graphics.theme_revision == 0 && snapshot.theme_layout != nullptr) {
        AdjustLauncherStartupPosition(window);
    }
    UploadLauncherTheme(graphics, snapshot.theme_layout);
    const float surface_alpha = snapshot.theme_layout != nullptr && snapshot.theme_layout->HasBackground() &&
        graphics.theme_background != nullptr ? snapshot.theme_layout->layout.surface_opacity : 1.0f;
    const bool surface_changed = GetPlatformUiSurfaceAlpha() != surface_alpha;
    if (surface_changed) SetPlatformUiSurfaceAlpha(surface_alpha);
    const bool custom_changed = wanted_palette == PlatformUiPalette::Custom &&
        GetPlatformUiCustomColors() != snapshot.custom_colors;
    if (custom_changed) SetPlatformUiCustomColors(snapshot.custom_colors);
    if (GetPlatformUiPalette() != wanted_palette || custom_changed || surface_changed) {
        SetPlatformUiPalette(wanted_palette);
        ApplyLauncherDpiScale();
        graphics.redraw_required = true;
    }

    const auto& io = ImGui::GetIO();
    const float band_top = Scale(kLauncherBandTop);
    ImGui::SetNextWindowPos(ImVec2(0.0f, band_top));
    ImGui::SetNextWindowSize(ImVec2(io.DisplaySize.x, io.DisplaySize.y - band_top));
    ImGui::PushStyleVar(ImGuiStyleVar_WindowPadding, {0.0f, 0.0f});
    ImGui::Begin((std::string(ABC_BRAND_PASCAL) + "LauncherRoot").c_str(), nullptr,
        ImGuiWindowFlags_NoDecoration | ImGuiWindowFlags_NoMove | ImGuiWindowFlags_NoResize |
        ImGuiWindowFlags_NoSavedSettings | ImGuiWindowFlags_NoScrollbar | ImGuiWindowFlags_NoScrollWithMouse |
        ImGuiWindowFlags_NoBringToFrontOnFocus | ImGuiWindowFlags_NoBackground);
    const ImVec2 origin = ImGui::GetWindowPos();
    const ImVec2 size = ImGui::GetWindowSize();
    if (snapshot.theme_layout == nullptr) {
        ImGui::GetWindowDrawList()->AddRectFilled(origin, {origin.x + size.x, origin.y + size.y},
            ImGui::GetColorU32(ThemeColor(PlatformUiSurfaceColor())), Scale(20.0f));
    }
    DrawLauncherThemeImages(graphics, snapshot.theme_layout, origin, size, false);
    glass::CaptureBackdrop(ImGui::GetWindowDrawList());
    DrawLauncherTitleBar(window, graphics, title_utf8);
    DrawLauncherModes(selected_tab, controller, spec, snapshot, translator);

    const ImVec2 card_min(origin.x + Scale(14.0f), ImGui::GetCursorScreenPos().y);
    const ImVec2 card_max(origin.x + size.x - Scale(14.0f), origin.y + size.y - Scale(14.0f));
    glass::SurfaceOptions card;
    card.variant = glass::Variant::Regular;
    card.rounding = Scale(20.0f);
    card.scale = g_launcher_dpi_scale;
    card.shadow = false;
    glass::DrawSurface(ImGui::GetWindowDrawList(), card_min, card_max, card);

    ImGui::SetCursorScreenPos(card_min);
    ImGui::PushStyleVar(ImGuiStyleVar_WindowPadding, Scale(20.0f, 18.0f));
    ImGui::PushStyleColor(ImGuiCol_ChildBg, {0.0f, 0.0f, 0.0f, 0.0f});
    ImGui::BeginChild("LauncherBody", {size.x - Scale(28.0f), -Scale(14.0f)},
        ImGuiChildFlags_AlwaysUseWindowPadding, ImGuiWindowFlags_NoScrollbar);
    const int settings_tab = static_cast<int>(spec.extra_tabs.size()) + 1;
    if (selected_tab == 0) {
        DrawLaunchMode(window, graphics, controller, spec, snapshot, translator, runtime_root, payload_root);
    } else if (selected_tab == settings_tab) {
        DrawSettingsMode(window, graphics, controller, spec, snapshot, translator, runtime_root, payload_root);
    } else {
        const auto& extra = spec.extra_tabs[static_cast<std::size_t>(selected_tab - 1)];
        if (extra.draw_with_context) {
            LauncherTabContext tab_ctx{
                .window = window,
                .device = graphics.device.Get(),
                .context = graphics.context.Get(),
                .translator = &translator,
                .dpi_scale = g_launcher_dpi_scale,
                .busy = snapshot.busy,
                .selected_client = snapshot.selected_client,
                .game_directory = snapshot.game_directory,
                .launcher_executable = snapshot.launcher_executable,
                .runtime_root = runtime_root,
                .payload_root = payload_root,
                .request_redraw = [&graphics] { graphics.redraw_required = true; },
            };
            extra.draw_with_context(tab_ctx);
        } else if (extra.draw) {
            extra.draw(window, translator, g_launcher_dpi_scale, snapshot.busy);
        }
    }
    ImGui::EndChild();
    ImGui::PopStyleColor();
    ImGui::PopStyleVar();
    DrawLauncherThemeImages(graphics, snapshot.theme_layout, origin, size, true);
    DrawUpdatePrompt(controller, spec, snapshot, translator);
    ImGui::End();
    ImGui::PopStyleVar();
}

bool IsLauncherInteraction(const UINT message) noexcept {
    return (message >= WM_MOUSEFIRST && message <= WM_MOUSELAST) ||
        (message >= WM_KEYFIRST && message <= WM_KEYLAST) ||
        message == WM_MOUSELEAVE || message == WM_SETFOCUS || message == WM_KILLFOCUS ||
        message == WM_SIZE || message == WM_DPICHANGED || message == WM_PAINT;
}

void WaitForLauncherFrame(HANDLE timer, const std::chrono::steady_clock::duration remaining) {
    using namespace std::chrono;
    if (timer != nullptr) {
        LARGE_INTEGER due{};
        due.QuadPart = -ceil<duration<long long, std::ratio<1, 10000000>>>(remaining).count();
        if (SetWaitableTimer(timer, &due, 0, nullptr, nullptr, FALSE)) {
            MsgWaitForMultipleObjectsEx(1, &timer, INFINITE, QS_ALLINPUT, MWMO_INPUTAVAILABLE);
            return;
        }
    }
    MsgWaitForMultipleObjectsEx(0, nullptr, static_cast<DWORD>(ceil<milliseconds>(remaining).count()),
        QS_ALLINPUT, MWMO_INPUTAVAILABLE);
}

}  // namespace

int RunLauncherApp(HINSTANCE instance, PWSTR command_line, LauncherAppSpec spec) {
    static_cast<void>(SetProcessDpiAwarenessContext(DPI_AWARENESS_CONTEXT_PER_MONITOR_AWARE_V2));
    if (spec.require_administrator) {
        const auto admin = EnsureAdministrator(command_line);
        if (!admin.run_current_process) return admin.exit_code;
    }

    int argument_count{};
    LPWSTR* arguments = CommandLineToArgvW(GetCommandLineW(), &argument_count);
    DWORD parent_process{};
    if (arguments != nullptr) {
        if (argument_count == 3 && std::wstring_view(arguments[1]) == L"--wait-for-update") {
            wchar_t* end{};
            parent_process = wcstoul(arguments[2], &end, 10);
            if (end == arguments[2] || *end != L'\0' || parent_process == GetCurrentProcessId()) {
                LocalFree(arguments);
                return ERROR_INVALID_PARAMETER;
            }
        }
        LocalFree(arguments);
    }
    if (parent_process != 0) {
        const HANDLE parent = OpenProcess(SYNCHRONIZE, FALSE, parent_process);
        if (parent != nullptr) {
            const DWORD waited = WaitForSingleObject(parent, 60000);
            CloseHandle(parent);
            if (waited != WAIT_OBJECT_0) return ERROR_TIMEOUT;
        } else if (GetLastError() != ERROR_INVALID_PARAMETER) {
            return static_cast<int>(GetLastError());
        }
    }

    if (spec.window_title.empty()) {
        spec.window_title = Utf8Wide(ABC_BRAND_PASCAL) + L"Launcher";
    }
    if (spec.runtime_directory_name.empty()) {
        spec.runtime_directory_name = Utf8Wide(ABC_BRAND_PASCAL);
    }
    if (spec.clients.empty()) {
        LauncherClientSpec fallback;
        fallback.key = "default";
        fallback.label = "Default";
        fallback.game_executable = ABC_LAUNCHER_GAME_EXECUTABLE_W;
        spec.clients.push_back(std::move(fallback));
    }

    const HMODULE system_dwmapi = LoadSystemDwmapi();
    if (system_dwmapi == nullptr) return static_cast<int>(GetLastError());

    const std::filesystem::path exe_dir = ExecutableDirectory();
    const std::filesystem::path runtime_root = exe_dir / spec.runtime_directory_name;
    const std::filesystem::path ini_path = !spec.ini_relative_path.empty()
        ? (runtime_root / spec.ini_relative_path)
        : (runtime_root / L"config" / ABC_BRAND_CONFIG_INI_W);

    const AnalyzerConfig ini_config = AnalyzerConfig::Load(ini_path);
    const auto loaded_cfg = spec.load_config
        ? spec.load_config(exe_dir)
        : LoadLauncherConfig(DefaultLauncherConfigPath(exe_dir), spec.default_theme);
    auto initial_config = loaded_cfg.config;
    if (!loaded_cfg.loaded) {
        initial_config.close_after_attach = spec.default_close_after_attach;
        initial_config.skip_official_launcher = spec.default_skip_official_launcher;
        if (spec.default_frame_rate > 0) initial_config.frame_rate_limit = spec.default_frame_rate;
        if (!spec.default_theme.empty()) initial_config.theme = spec.default_theme;
    }
    if (initial_config.selected_client.empty() ||
        std::none_of(spec.clients.begin(), spec.clients.end(), [&](const auto& c) {
            return c.key == initial_config.selected_client;
        })) {
        initial_config.selected_client = spec.clients.front().key;
    }

    SetPlatformUiPalette(ParsePlatformUiPalette(initial_config.theme));
    const auto language = initial_config.language.empty() || initial_config.language == "auto"
        ? ini_config.platform_language
        : ParseLanguagePreference(initial_config.language).preference;
    const auto locale = ResolveUserLocale(language);
    const auto translator_result = LoadHostCatalog(locale.locale, runtime_root / L"locales" / L"host");
    if (translator_result.translator == nullptr) return ERROR_RESOURCE_DATA_NOT_FOUND;
    const std::shared_ptr<const Translator> translator = translator_result.translator;

    struct ComGuard final {
        HRESULT hr;
        ComGuard() noexcept : hr(CoInitializeEx(nullptr, COINIT_APARTMENTTHREADED | COINIT_DISABLE_OLE1DDE)) {}
        ~ComGuard() { if (SUCCEEDED(hr)) CoUninitialize(); }
        ComGuard(const ComGuard&) = delete;
        ComGuard& operator=(const ComGuard&) = delete;
    } com_guard;
    const std::wstring class_name = Utf8Wide(ABC_BRAND_PASCAL) + L"LauncherDesktopClass";
    WNDCLASSEXW window_class{
        .cbSize = sizeof(window_class),
        .style = CS_CLASSDC,
        .lpfnWndProc = WindowProc,
        .hInstance = instance,
        .hIcon = LoadIconW(instance, MAKEINTRESOURCEW(spec.icon_resource_id)),
        .hCursor = LoadCursorW(nullptr, IDC_ARROW),
        .lpszClassName = class_name.c_str(),
        .hIconSm = LoadIconW(instance, MAKEINTRESOURCEW(spec.icon_resource_id)),
    };
    if (RegisterClassExW(&window_class) == 0) return 1;

    g_launcher_dpi_scale = DpiScale(GetDpiForSystem());
    MONITORINFO monitor{sizeof(monitor)};
    POINT cursor{};
    GetCursorPos(&cursor);
    RECT work{0, 0, GetSystemMetrics(SM_CXSCREEN), GetSystemMetrics(SM_CYSCREEN)};
    if (GetMonitorInfoW(MonitorFromPoint(cursor, MONITOR_DEFAULTTOPRIMARY), &monitor)) {
        work = monitor.rcWork;
    }
    const int work_width = (std::max)(1L, work.right - work.left);
    const int work_height = (std::max)(1L, work.bottom - work.top);
    const int initial_width = (std::min)(work_width, static_cast<int>(Scale(kLauncherCanvasWidth)));
    const int initial_height = (std::min)(work_height,
        static_cast<int>(Scale(kLauncherCanvasHeight) + Scale(kLauncherBandTop)));
    const int initial_x = work.left + (work_width - initial_width) / 2;
    const int initial_y = work.top + (work_height - initial_height) / 2;

    const HWND window = CreateWindowExW(
        kDesktopWindowExtendedStyle, window_class.lpszClassName, spec.window_title.c_str(),
        kDesktopWindowStyle, initial_x, initial_y, initial_width, initial_height,
        nullptr, nullptr, instance, nullptr);
    if (window == nullptr) {
        UnregisterClassW(window_class.lpszClassName, instance);
        return 2;
    }

    Graphics graphics;
    g_graphics = &graphics;
    if (!CreateGraphics(window, graphics)) {
        DestroyWindow(window);
        UnregisterClassW(window_class.lpszClassName, instance);
        g_graphics = nullptr;
        return 3;
    }

    if (spec.accept_dropped_files) {
        DragAcceptFiles(window, TRUE);
    }
    g_window_message_filter = spec.on_window_message;

    std::jthread telemetry_worker;
    if (spec.enable_telemetry && ini_config.telemetry_enabled) {
        TelemetryOptions telemetry_options;
        if (!ini_config.telemetry_endpoint.empty()) telemetry_options.endpoint = ini_config.telemetry_endpoint;
        telemetry_options.language = LocaleName(translator->locale());
        telemetry_options.mode = "launcher";
        LauncherTelemetryUsage usage{
            .theme = initial_config.theme,
            .custom_background = !initial_config.artwork.background.empty() &&
                initial_config.artwork.background_mode != 0,
        };
        if (!telemetry_options.endpoint.empty()) {
            telemetry_worker = std::jthread([telemetry_options, usage](std::stop_token stop) {
                ReportLauncherUsage(telemetry_options, usage, stop);
            });
        }
    }

    IMGUI_CHECKVERSION();
    ImGui::CreateContext();
    SetPlatformUiRuntimeRoot(runtime_root);
    std::vector<char32_t> baked_icons(kLauncherIcons.begin(), kLauncherIcons.end());
    for (const char32_t cp : spec.extra_icons) {
        if (std::find(baked_icons.begin(), baked_icons.end(), cp) == baked_icons.end()) {
            baked_icons.push_back(cp);
        }
    }
    static_cast<void>(ConfigurePlatformUiFontAtlas(runtime_root,
        PlatformUiFontBake{.scales = kLauncherFontScales, .icons = baked_icons,
            .tight_atlas = true, .symbol_blocks = false}));
    g_launcher_dpi_scale = DpiScale(GetDpiForWindow(window));
    ApplyLauncherDpiScale();
    ImGuiIO& io = ImGui::GetIO();
    io.ConfigFlags |= ImGuiConfigFlags_NavEnableKeyboard;
    io.ConfigNavCursorVisibleAuto = false;
    io.ConfigNavEscapeClearFocusWindow = true;
    io.IniFilename = nullptr;

    if (!ImGui_ImplWin32_Init(window) ||
        !ImGui_ImplDX11_Init(graphics.device.Get(), graphics.context.Get())) {
        ImGui::DestroyContext();
        graphics = {};
        DestroyWindow(window);
        UnregisterClassW(window_class.lpszClassName, instance);
        g_graphics = nullptr;
        return 4;
    }
    static_cast<void>(glass::InitializeRenderer(graphics.device.Get(), graphics.context.Get(), false));
    if (ImGui_ImplDX11_CreateDeviceObjects()) {
        ReleasePlatformUiFontAtlas(PlatformUiFontRetention::Minimal);
    }
    ApplyLauncherDpiScale();
    LoadLogo(graphics, spec);

    initial_config.language = std::string(LanguagePreferenceName(language));
    LauncherController controller(exe_dir, runtime_root, ini_path, spec, initial_config, translator);
    controller.AttachWindow(window);

    const std::string title_utf8 = WideUtf8(spec.window_title);
    bool running = true;
    bool window_shown = false;
    using Clock = std::chrono::steady_clock;
    const HANDLE frame_timer = CreateWaitableTimerExW(
        nullptr, nullptr, CREATE_WAITABLE_TIMER_HIGH_RESOLUTION, TIMER_MODIFY_STATE | SYNCHRONIZE);
    constexpr auto interaction_tail = std::chrono::milliseconds(500);
    auto previous_frame = Clock::now();
    auto active_until = previous_frame + interaction_tail;
    LauncherDrawing drawing;
    int selected_tab = 0;
    int frame_rate_limit = initial_config.frame_rate_limit;

    while (running) {
        MSG message{};
        while (PeekMessageW(&message, nullptr, 0, 0, PM_REMOVE)) {
            if (IsLauncherInteraction(message.message)) active_until = Clock::now() + interaction_tail;
            TranslateMessage(&message);
            DispatchMessageW(&message);
            if (message.message == WM_QUIT) running = false;
        }
        if (!running) break;
        if (g_launcher_dpi_changed) ApplyLauncherDpiScale();
        if (IsIconic(window)) {
            MsgWaitForMultipleObjectsEx(0, nullptr, INFINITE, QS_ALLINPUT, MWMO_INPUTAVAILABLE);
            continue;
        }
        const auto now = Clock::now();
        const auto period = now < active_until
            ? std::chrono::nanoseconds(1'000'000'000 / (std::max)(frame_rate_limit, 1))
            : std::chrono::milliseconds(125);
        const auto due = previous_frame + period;
        if (now < due) {
            WaitForLauncherFrame(frame_timer, due - now);
            continue;
        }
        previous_frame = now - due < period ? due : now;
        if (graphics.render_target == nullptr && !CreateRenderTarget(graphics)) continue;

        controller.PollProcesses();
        controller.AutoCheckUpdates();
        const auto snapshot = controller.Snapshot();
        frame_rate_limit = snapshot.frame_rate_limit;

        ImGui_ImplDX11_NewFrame();
        ImGui_ImplWin32_NewFrame();
        ImGui::NewFrame();
        DrawLauncherFrame(window, graphics, controller, spec, title_utf8, snapshot, selected_tab,
            snapshot.translator != nullptr ? *snapshot.translator : *translator,
            runtime_root, exe_dir);
        if (snapshot.restart_pending || snapshot.close_pending) {
            PostMessageW(window, WM_CLOSE, 0, 0);
        }
        if (!ImGui::IsAnyMouseDown()) controller.FlushSettings();
        if (ImGui::IsAnyMouseDown()) active_until = now + interaction_tail;
        ImGui::Render();

        ImDrawData* const data = ImGui::GetDrawData();
        glass::PrepareDrawData(data, /*retain_desktop_layer=*/true);
        const int first_change = drawing.Compare(*data, graphics.redraw_required);
        if (first_change >= 0) {
            auto damage = drawing.Render(graphics, *data, first_change);
            DXGI_PRESENT_PARAMETERS update{};
            if (damage) {
                update.DirtyRectsCount = 1;
                update.pDirtyRects = &*damage;
            }
            const HRESULT presented = graphics.swap_chain->Present1(0, 0, &update);
            graphics.redraw_required = presented != S_OK;
        }
        if (!window_shown && (snapshot.theme_layout == nullptr || graphics.theme_revision != 0)) {
            window_shown = true;
            ShowWindow(window, SW_SHOWDEFAULT);
            UpdateWindow(window);
        }
    }

    if (frame_timer != nullptr) CloseHandle(frame_timer);
    g_window_message_filter = {};
    telemetry_worker.request_stop();
    if (telemetry_worker.joinable()) telemetry_worker.join();
    controller.AttachWindow(nullptr);
    glass::ShutdownRenderer();
    ImGui_ImplDX11_Shutdown();
    ImGui_ImplWin32_Shutdown();
    ImGui::DestroyContext();
    g_graphics = nullptr;
    graphics = {};
    DestroyWindow(window);
    UnregisterClassW(window_class.lpszClassName, instance);
    return 0;
}

}  // namespace launcher_ui
ABC_NAMESPACE_END
