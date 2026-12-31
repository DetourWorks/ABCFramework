#include <abc/launcher_ui/launcher_config.hpp>

#include <abc/i18n.hpp>
#include <abc/path_utf8.hpp>

#include <nlohmann/json.hpp>

#include <algorithm>
#include <charconv>
#include <cmath>
#include <cstdio>
#include <fstream>
#include <string>
#include <system_error>

ABC_NAMESPACE_BEGIN
namespace launcher_ui {
namespace {

constexpr std::uint64_t kMaximumConfigurationBytes = 64U * 1024U;
constexpr int kConfigurationSchemaVersion = 1;

std::wstring Utf8ToWide(std::string_view value) {
    if (value.empty()) return {};
    const int size = MultiByteToWideChar(
        CP_UTF8, MB_ERR_INVALID_CHARS, value.data(), static_cast<int>(value.size()), nullptr, 0);
    if (size <= 0) return {};
    std::wstring result(static_cast<std::size_t>(size), L'\0');
    if (MultiByteToWideChar(
            CP_UTF8, MB_ERR_INVALID_CHARS, value.data(), static_cast<int>(value.size()),
            result.data(), size) != size) {
        return {};
    }
    return result;
}

std::string ValidLauncherTheme(std::string_view name, std::string_view fallback) {
    const auto palette = ParsePlatformUiPalette(name);
    if (ToString(palette) == name) return std::string(name);
    return std::string(fallback);
}

std::string HexColorText(const PlatformUiColor color) {
    const auto channel = [](const float value) {
        return static_cast<unsigned>(std::lround(std::clamp(value, 0.0f, 1.0f) * 255.0f));
    };
    char text[8]{};
    std::snprintf(text, sizeof(text), "#%02x%02x%02x",
        channel(color.red), channel(color.green), channel(color.blue));
    return text;
}

std::string JsonString(const nlohmann::json& object, const char* key, std::string fallback = {}) {
    const auto it = object.find(key);
    return (it != object.end() && it->is_string()) ? it->get<std::string>() : std::move(fallback);
}

bool JsonBool(const nlohmann::json& object, const char* key, bool fallback) noexcept {
    const auto it = object.find(key);
    return (it != object.end() && it->is_boolean()) ? it->get<bool>() : fallback;
}

int JsonInt(const nlohmann::json& object, const char* key, int fallback) noexcept {
    const auto it = object.find(key);
    return (it != object.end() && it->is_number_integer()) ? it->get<int>() : fallback;
}

float JsonFloat(const nlohmann::json& object, const char* key, float fallback) noexcept {
    const auto it = object.find(key);
    return (it != object.end() && it->is_number()) ? it->get<float>() : fallback;
}

PlatformUiColor ReadHexColor(
    const nlohmann::json& object, const char* key, const PlatformUiColor fallback) {
    const auto item = object.find(key);
    if (item == object.end() || !item->is_string()) return fallback;
    std::string_view value = item->get_ref<const std::string&>();
    if (value.size() == 7 && value.front() == '#') value.remove_prefix(1);
    if (value.size() != 6) return fallback;
    unsigned rgb{};
    const auto parsed = std::from_chars(value.data(), value.data() + value.size(), rgb, 16);
    if (parsed.ec != std::errc{} || parsed.ptr != value.data() + value.size()) return fallback;
    return {
        static_cast<float>((rgb >> 16) & 255U) / 255.0f,
        static_cast<float>((rgb >> 8) & 255U) / 255.0f,
        static_cast<float>(rgb & 255U) / 255.0f,
        1.0f,
    };
}

}  // namespace

int LauncherFrameRatePreset(const double value) noexcept {
    int best = kLauncherDefaultFrameRate;
    double best_distance = 1e9;
    for (const int rate : kLauncherFrameRates) {
        const double distance = std::abs(value - static_cast<double>(rate));
        if (distance < best_distance) {
            best_distance = distance;
            best = rate;
        }
    }
    return best;
}

std::filesystem::path DefaultLauncherConfigPath(
    const std::filesystem::path& payload_root) noexcept {
    try {
        if (payload_root.empty()) return {};
        return payload_root.lexically_normal() / (Utf8ToWide(ABC_BRAND_PASCAL) + L"Launcher.json");
    } catch (...) {
        return {};
    }
}

LauncherConfigLoadResult LoadLauncherConfig(
    const std::filesystem::path& path, const std::string_view default_theme) noexcept {
    LauncherConfigLoadResult result;
    result.config.theme = std::string(default_theme);
    try {
        if (path.empty()) {
            result.win32_error = ERROR_PATH_NOT_FOUND;
            result.message = "launcher configuration path is unavailable";
            return result;
        }
        std::ifstream input(path, std::ios::binary | std::ios::ate);
        if (!input) {
            result.win32_error = ERROR_FILE_NOT_FOUND;
            result.message = "launcher configuration does not exist";
            return result;
        }
        const auto end = input.tellg();
        if (end < 0 || static_cast<std::uint64_t>(end) > kMaximumConfigurationBytes) {
            result.win32_error = ERROR_FILE_TOO_LARGE;
            result.message = "launcher configuration exceeds size limit";
            return result;
        }
        std::string text(static_cast<std::size_t>(end), '\0');
        input.seekg(0, std::ios::beg);
        if (!text.empty() && !input.read(text.data(), static_cast<std::streamsize>(text.size()))) {
            result.win32_error = ERROR_READ_FAULT;
            result.message = "launcher configuration could not be read";
            return result;
        }

        const auto document = nlohmann::json::parse(text, nullptr, false);
        if (document.is_discarded() || !document.is_object()) {
            result.win32_error = ERROR_INVALID_DATA;
            result.message = "launcher configuration is not a valid JSON object";
            return result;
        }

        if (const auto theme = document.find("theme"); theme != document.end() && theme->is_string()) {
            result.config.theme = ValidLauncherTheme(theme->get_ref<const std::string&>(), default_theme);
        }
        result.config.selected_client = JsonString(document, "selectedClient", "default");
        if (const auto clients = document.find("clients"); clients != document.end() && clients->is_object()) {
            for (const auto& [key, entry] : clients->items()) {
                if (!entry.is_object()) continue;
                LauncherClientPaths paths;
                paths.game_directory = Utf8ToWide(JsonString(entry, "gameDirectory"));
                paths.launcher_executable = Utf8ToWide(JsonString(entry, "launcherExecutable"));
                result.config.clients[key] = std::move(paths);
            }
        } else if (const auto legacy_dir = document.find("gameDirectory");
                   legacy_dir != document.end() && legacy_dir->is_string()) {
            result.config.ForClient("default").game_directory =
                Utf8ToWide(legacy_dir->get_ref<const std::string&>());
        }

        result.config.skip_official_launcher = JsonBool(document, "skipOfficialLauncher", true);
        result.config.close_after_attach = JsonBool(document, "closeAfterAttach", false);
        result.config.compatibility_mode = JsonBool(document, "compatibilityMode", false);

        if (const auto lang = document.find("language"); lang != document.end() && lang->is_string()) {
            const auto& value = lang->get_ref<const std::string&>();
            result.config.language = value.empty()
                ? std::string{"auto"}
                : std::string(LanguagePreferenceName(ParseLanguagePreference(value).preference));
        }
        if (const auto artwork = document.find("artwork");
            artwork != document.end() && artwork->is_object()) {
            result.config.artwork.background = JsonString(*artwork, "background");
            result.config.artwork.background_mode =
                std::clamp(JsonInt(*artwork, "backgroundMode", -1), -1, 3);
            result.config.artwork.surface_opacity =
                std::clamp(JsonFloat(*artwork, "surfaceOpacity", -1.0f), -1.0f, 1.0f);
        }
        if (const auto colors = document.find("customColors");
            colors != document.end() && colors->is_object()) {
            auto& target = result.config.custom_colors;
            target.accent = ReadHexColor(*colors, "accent", target.accent);
            target.text = ReadHexColor(*colors, "text", target.text);
            target.window_background = ReadHexColor(*colors, "windowBackground", target.window_background);
            target.child_background = ReadHexColor(*colors, "childBackground", target.child_background);
            target.border = ReadHexColor(*colors, "border", target.border);
        }
        if (const auto view = document.find("view"); view != document.end() && view->is_object()) {
            if (const auto limit = view->find("frameRateLimit");
                limit != view->end() && limit->is_number_integer()) {
                result.config.frame_rate_limit = LauncherFrameRatePreset(limit->get<double>());
            }
        }
        if (const auto update = document.find("update"); update != document.end() && update->is_object()) {
            result.config.update.auto_check = JsonBool(*update, "autoCheck", true);
            result.config.update.endpoint = JsonString(*update, "endpoint");
            result.config.update.skipped_version = JsonString(*update, "skippedVersion");
        }
        result.loaded = true;
        result.message = "launcher configuration loaded";
    } catch (const std::exception& error) {
        result.win32_error = ERROR_INVALID_DATA;
        result.message = error.what();
    } catch (...) {
        result.win32_error = ERROR_INVALID_DATA;
        result.message = "launcher configuration is invalid";
    }
    return result;
}

LauncherConfigSaveResult SaveLauncherConfig(
    const std::filesystem::path& path, const LauncherConfig& config) noexcept {
    LauncherConfigSaveResult result;
    std::filesystem::path temporary;
    try {
        if (path.empty()) {
            result.win32_error = ERROR_PATH_NOT_FOUND;
            result.message = "launcher configuration path is unavailable";
            return result;
        }
        std::error_code error;
        if (path.has_parent_path()) std::filesystem::create_directories(path.parent_path(), error);
        if (error) {
            result.win32_error = static_cast<DWORD>(error.value());
            result.message = "launcher configuration directory could not be created";
            return result;
        }
        nlohmann::json clients = nlohmann::json::object();
        for (const auto& [key, entry] : config.clients) {
            clients[key] = {
                {"gameDirectory", PathToUtf8(entry.game_directory)},
                {"launcherExecutable", PathToUtf8(entry.launcher_executable)},
            };
        }
        const nlohmann::json document{
            {"schemaVersion", kConfigurationSchemaVersion},
            {"selectedClient", config.selected_client},
            {"clients", std::move(clients)},
            {"skipOfficialLauncher", config.skip_official_launcher},
            {"closeAfterAttach", config.close_after_attach},
            {"compatibilityMode", config.compatibility_mode},
            {"theme", ValidLauncherTheme(config.theme, "paper")},
            {"language", config.language.empty()
                ? std::string{"auto"}
                : std::string(LanguagePreferenceName(ParseLanguagePreference(config.language).preference))},
            {"artwork", {
                {"background", config.artwork.background},
                {"backgroundMode", std::clamp(config.artwork.background_mode, -1, 3)},
                {"surfaceOpacity", std::clamp(config.artwork.surface_opacity, -1.0f, 1.0f)},
            }},
            {"customColors", {
                {"accent", HexColorText(config.custom_colors.accent)},
                {"text", HexColorText(config.custom_colors.text)},
                {"windowBackground", HexColorText(config.custom_colors.window_background)},
                {"childBackground", HexColorText(config.custom_colors.child_background)},
                {"border", HexColorText(config.custom_colors.border)},
            }},
            {"view", {{"frameRateLimit", LauncherFrameRatePreset(config.frame_rate_limit)}}},
            {"update", {
                {"autoCheck", config.update.auto_check},
                {"endpoint", config.update.endpoint},
                {"skippedVersion", config.update.skipped_version},
            }},
        };
        const std::string text = document.dump(2) + '\n';
        if (text.size() > kMaximumConfigurationBytes) {
            result.win32_error = ERROR_FILE_TOO_LARGE;
            result.message = "launcher configuration exceeds 64 KiB";
            return result;
        }
        temporary = path.wstring() + L".tmp-" + std::to_wstring(GetCurrentProcessId()) +
            L"-" + std::to_wstring(GetCurrentThreadId());
        std::ofstream output(temporary, std::ios::binary | std::ios::trunc);
        if (!output) {
            result.win32_error = GetLastError();
            if (result.win32_error == ERROR_SUCCESS) result.win32_error = ERROR_OPEN_FAILED;
            result.message = "launcher configuration temporary file could not be opened";
            return result;
        }
        output.write(text.data(), static_cast<std::streamsize>(text.size()));
        output.flush();
        output.close();
        if (!output) {
            result.win32_error = ERROR_WRITE_FAULT;
            result.message = "launcher configuration could not be written";
            std::filesystem::remove(temporary, error);
            return result;
        }
        if (MoveFileExW(
                temporary.c_str(), path.c_str(),
                MOVEFILE_REPLACE_EXISTING | MOVEFILE_WRITE_THROUGH) == FALSE) {
            result.win32_error = GetLastError();
            result.message = "launcher configuration could not be replaced atomically";
            std::filesystem::remove(temporary, error);
            return result;
        }
        result.message = "launcher configuration saved";
    } catch (const std::exception& error) {
        result.win32_error = ERROR_WRITE_FAULT;
        result.message = error.what();
        std::error_code ignored;
        if (!temporary.empty()) std::filesystem::remove(temporary, ignored);
    } catch (...) {
        result.win32_error = ERROR_WRITE_FAULT;
        result.message = "launcher configuration could not be saved";
        std::error_code ignored;
        if (!temporary.empty()) std::filesystem::remove(temporary, ignored);
    }
    return result;
}

}  // namespace launcher_ui
ABC_NAMESPACE_END
