#include <abc/host_ui_service.hpp>
#include "host_ui_navigation.hpp"
#include <abc/plugin_ui_contracts.hpp>
#include <abc/liquid_glass.hpp>
#include <abc/platform_ui_theme.hpp>
#include <abc/thread_local_value.hpp>
#include <abc/ui_config.hpp>

#include <imgui.h>
#include <imgui_internal.h>

#include <algorithm>
#include <array>
#include <atomic>
#include <charconv>
#include <cmath>
#include <cstddef>
#include <cstdint>
#include <cstring>
#include <cctype>
#include <limits>
#include <mutex>
#include <optional>
#include <string>
#include <string_view>
#include <unordered_map>
#include <vector>

ABC_NAMESPACE_BEGIN
namespace {

const std::string kPluginWindowDragId = ABC_TEXT("#" ABC_BRAND_UPPER "_PLUGIN_WINDOW_DRAG");
const std::string kPluginWindowCollapseId = ABC_TEXT("#" ABC_BRAND_UPPER "_PLUGIN_WINDOW_COLLAPSE");
const std::string kPluginWindowPinId = ABC_TEXT("#" ABC_BRAND_UPPER "_PLUGIN_WINDOW_PIN");
const std::string kPluginWindowCloseId = ABC_TEXT("#" ABC_BRAND_UPPER "_PLUGIN_WINDOW_CLOSE");
const std::string kPluginWindowBodyId = ABC_TEXT("##" ABC_BRAND_LOWER "-plugin-window-body");

constexpr std::uint32_t Rgba(std::uint32_t red, std::uint32_t green,
    std::uint32_t blue, std::uint32_t alpha) noexcept {
    return red | (green << 8U) | (blue << 16U) | (alpha << 24U);
}

std::atomic_bool g_menus_collapsed{};
std::atomic_bool g_all_hidden{};
std::atomic_bool g_presented_window{};
std::atomic_bool g_menu_state_pending{true};
std::atomic_bool g_management_expansion_requested{};
std::atomic_bool g_developer_mode{};
std::atomic_bool g_plugin_draw_suppressed{};
std::atomic<PlatformInputCapturePolicy> g_input_capture_policy{
    PlatformInputCapturePolicy::Automatic};
std::mutex g_external_url_mutex;
std::optional<std::string> g_pending_external_url;
ThreadLocalScalar<bool> g_apply_menu_state;
ThreadLocalScalar<bool> g_frame_menus_collapsed;
std::unordered_map<ImGuiID, bool> g_window_locks;
ImRect g_navigation_bounds;

struct HostUiWindowScope {
    bool plugin_body_child_open{};
    ImGuiWindow* plugin_body_window{};
};

ThreadLocalObject<std::vector<HostUiWindowScope>> g_host_ui_window_scopes;

constexpr float kPluginWindowHeaderHeight = 42.0F;
constexpr float kPluginWindowBodyPadding = 12.0F;
constexpr float kPluginWindowActionSize = 30.0F;
constexpr float kPluginWindowActionGap = 4.0F;
constexpr float kPluginWindowActionRightInset = 12.0F;
struct PluginWindowChromeState {
    bool manually_collapsed{};
    bool presented{};
    bool center_after_fit{};
    bool fit_after_expand{};
    bool host_collapsed{};
    bool pinned{};
    bool auto_fit_after_expand{};
    bool auto_fit_recovery{};
    std::uint8_t body_auto_fit_frames_x{};
    std::uint8_t body_auto_fit_frames_y{};
    ImVec2 expanded_size{};
    ImVec2 viewport_size{};
};

std::unordered_map<ImGuiID, PluginWindowChromeState> g_plugin_window_chrome;

bool IsWindowLocked(const ImGuiID id) noexcept {
    const auto found = g_window_locks.find(id);
    return found != g_window_locks.end() && found->second;
}

bool IsPluginWindowCollapsed(const PluginWindowChromeState& state) noexcept {
    return state.manually_collapsed || state.host_collapsed;
}

bool HasPluginWindowExpandedSize(const PluginWindowChromeState& state) noexcept {
    return state.expanded_size.x > 0.0F ||
        state.expanded_size.y > kPluginWindowHeaderHeight;
}

bool PluginWindowHasPendingAutoFit(const ImGuiWindow& window) noexcept {
    return window.AutoFitFramesX > 0 || window.AutoFitFramesY > 0;
}

bool CapturePluginWindowExpandedSize(
    PluginWindowChromeState& state, const ImGuiWindow& window) noexcept {
    const bool auto_fit_x = window.AutoFitFramesX > 0;
    const bool auto_fit_y = window.AutoFitFramesY > 0;
    // A zero dimension tells ImGui to preserve auto-fit on that axis. Retain
    // fixed dimensions independently so a 360x0 request does not become 0x0.
    if (auto_fit_x) {
        state.expanded_size.x = 0.0F;
    } else if (window.SizeFull.x > 0.0F) {
        state.expanded_size.x = window.SizeFull.x;
    }
    if (auto_fit_y) {
        state.expanded_size.y = 0.0F;
    } else if (window.SizeFull.y > kPluginWindowHeaderHeight) {
        state.expanded_size.y = window.SizeFull.y;
    }
    return auto_fit_x || auto_fit_y;
}

bool PluginWindowNeedsAutoFitRecovery(const PluginWindowChromeState& state) noexcept {
    return state.auto_fit_after_expand || state.expanded_size.x <= 0.0F ||
        state.expanded_size.y <= 0.0F;
}

bool SynchronizePluginWindowHostCollapse(
    PluginWindowChromeState& state, const ImGuiWindow& window) noexcept {
    const bool was_collapsed = IsPluginWindowCollapsed(state);
    const bool host_was_collapsed = state.host_collapsed;
    state.host_collapsed =
        g_frame_menus_collapsed.Get() && !state.presented && !state.pinned && !IsWindowLocked(window.ID);
    const bool collapsed = IsPluginWindowCollapsed(state);
    if (!host_was_collapsed && state.host_collapsed && !state.manually_collapsed) {
        state.auto_fit_after_expand = CapturePluginWindowExpandedSize(state, window);
    }
    return was_collapsed != collapsed;
}

void SetNextPluginWindowCollapsedSize(const float header_width) {
    const auto width = ImGui::GetMainViewport()->Size.x;
    const auto fitted = width > 0.0F && header_width > width ? width * 0.94F : header_width;
    ImGui::SetNextWindowSize(ImVec2(fitted, kPluginWindowHeaderHeight), ImGuiCond_Always);
    ImGui::SetNextWindowSizeConstraints(
        ImVec2(0.0F, kPluginWindowHeaderHeight),
        ImVec2((std::numeric_limits<float>::max)(), kPluginWindowHeaderHeight));
}

void SetPluginWindowSizeFromChromeState(
    ImGuiWindow& window, PluginWindowChromeState& state) {
    if (IsPluginWindowCollapsed(state)) {
        ImGui::SetWindowSize(
            &window, ImVec2(window.SizeFull.x, kPluginWindowHeaderHeight), ImGuiCond_Always);
    } else if (HasPluginWindowExpandedSize(state) || state.auto_fit_after_expand) {
        state.auto_fit_recovery = PluginWindowNeedsAutoFitRecovery(state);
        state.auto_fit_after_expand = false;
        ImGui::SetWindowSize(&window, state.expanded_size, ImGuiCond_Always);
    }
}

void SetNextPluginWindowSizeFromChromeState(
    const float header_width, PluginWindowChromeState& state) {
    if (IsPluginWindowCollapsed(state)) {
        SetNextPluginWindowCollapsedSize(header_width);
    } else if (HasPluginWindowExpandedSize(state) || state.auto_fit_after_expand) {
        state.auto_fit_recovery = PluginWindowNeedsAutoFitRecovery(state);
        state.auto_fit_after_expand = false;
        ImGui::SetNextWindowSize(state.expanded_size, ImGuiCond_Always);
    }
}

enum class PluginWindowChromeGlyph {
    ChevronDown,
    ChevronUp,
    Pin,
    Close,
};

ImVec2 Offset(const ImVec2 value, const float x, const float y) noexcept {
    return {value.x + x, value.y + y};
}

ImU32 ToU32(const ImVec4& color) noexcept {
    return ImGui::ColorConvertFloat4ToU32(color);
}

ImVec4 ThemeColor(const PlatformUiColor& color) noexcept {
    return {color.red, color.green, color.blue, color.alpha};
}

ImVec4 ThemeColorWithAlpha(const PlatformUiColor& color, const float alpha) noexcept {
    return {color.red, color.green, color.blue, alpha};
}

const char* PluginWindowChromeGlyphText(const PluginWindowChromeGlyph glyph) noexcept {
    switch (glyph) {
    case PluginWindowChromeGlyph::ChevronDown: return "\xEE\x9C\x8D";
    case PluginWindowChromeGlyph::ChevronUp: return "\xEE\x9C\x8E";
    case PluginWindowChromeGlyph::Pin: return "\xEE\x9C\x98";
    case PluginWindowChromeGlyph::Close: return "\xEE\x9C\x91";
    }
    return "";
}

bool IsManagementShellTitle(const std::string_view title) noexcept {
    return title.find("###management-shell") != std::string_view::npos ||
        title.find(";management-shell;") != std::string_view::npos;
}

std::string EllipsizeWindowTitle(const std::string_view value, const float available) {
    if (available <= 0.0F) return {};
    if (ImGui::CalcTextSize(value.data(), value.data() + value.size()).x <= available) {
        return std::string(value);
    }
    constexpr std::string_view suffix{"..."};
    const float suffix_width =
        ImGui::CalcTextSize(suffix.data(), suffix.data() + suffix.size()).x;
    if (suffix_width > available) return {};
    const float target = available - suffix_width;
    std::size_t lo = 0U;
    std::size_t hi = value.size();
    while (lo < hi) {
        std::size_t mid = lo + (hi - lo + 1U) / 2U;
        while (mid > lo && mid < value.size() && (static_cast<unsigned char>(value[mid]) & 0xc0U) == 0x80U) {
            --mid;
        }
        if (mid == lo) {
            mid = lo + 1U;
            while (mid < hi && (static_cast<unsigned char>(value[mid]) & 0xc0U) == 0x80U) {
                ++mid;
            }
        }
        if (ImGui::CalcTextSize(value.data(), value.data() + mid).x <= target) {
            lo = mid;
        } else {
            std::size_t prev = mid - 1U;
            while (prev > lo && (static_cast<unsigned char>(value[prev]) & 0xc0U) == 0x80U) {
                --prev;
            }
            hi = prev;
        }
    }
    std::string result;
    result.reserve(lo + suffix.size());
    result.append(value.data(), lo);
    result.append(suffix);
    while (lo > 0U &&
           ImGui::CalcTextSize(result.data(), result.data() + result.size()).x > available) {
        --lo;
        while (lo > 0U && (static_cast<unsigned char>(value[lo]) & 0xc0U) == 0x80U) {
            --lo;
        }
        result.assign(value.data(), lo);
        result.append(suffix);
    }
    return result;
}

bool DrawPluginWindowChromeButton(
    ImGuiWindow& window, const ImRect& bounds, const char* const id_label,
    const PluginWindowChromeGlyph glyph, const char* const tooltip,
    const bool enabled, const bool selected = false) {
    const ImGuiID id = window.GetID(id_label);
    bool hovered{};
    bool held{};
    bool pressed{};
    if (enabled) {
        ImGui::KeepAliveID(id);
        pressed = ImGui::ButtonBehavior(bounds, id, &hovered, &held, ImGuiButtonFlags_NoNavFocus);
    } else {
        hovered = ImGui::IsMouseHoveringRect(bounds.Min, bounds.Max);
    }

    const auto& theme = PlatformUiTheme();
    const ImVec4 raised = ThemeColorWithAlpha(theme.text, 0.09F);
    const ImVec4 active = ThemeColorWithAlpha(theme.text, 0.15F);
    const ImVec4 accent = ThemeColor(theme.accent);
    const ImVec4 transparent(0.0F, 0.0F, 0.0F, 0.0F);
    static_cast<void>(raised);
    static_cast<void>(active);
    const ImVec4 background = selected ? ThemeColorWithAlpha(theme.accent, 0.16F) : transparent;
    // Hover only brightens the glyph; the glass under it never changes.
    const ImVec4 text = !enabled ? ThemeColorWithAlpha(theme.text_muted, 0.55F)
        : selected ? accent
        : hovered || held ? ThemeColor(theme.text) : ThemeColor(theme.text_muted);
    ImDrawList* const draw_list = window.DrawList;
    draw_list->AddRectFilled(bounds.Min, bounds.Max, ToU32(background), bounds.GetHeight() * 0.36F);
    const char* const glyph_text = PluginWindowChromeGlyphText(glyph);
    // Plugin content can select a CJK font, but these are host-owned icon glyphs.
    ImFont* const glyph_font = ImGui::GetIO().FontDefault;
    const float glyph_font_size = glyph_font != nullptr ? glyph_font->FontSize : ImGui::GetFontSize();
    const ImVec2 ink_center =
        glass::GlyphInkCenter(glyph_font, glyph_font_size, glyph_text);
    const ImVec2 button_center = bounds.GetCenter();
    draw_list->AddText(glyph_font, glyph_font_size,
        ImVec2(std::round(button_center.x - ink_center.x),
            std::round(button_center.y - ink_center.y)),
        ToU32(text), glyph_text);
    if (hovered && tooltip != nullptr) ImGui::SetTooltip("%s", tooltip);
    return pressed;
}

void DrawPluginWindowDragRegion(ImGuiWindow& window, const ImRect& bounds, const bool movable) {
    if (!movable || bounds.GetWidth() <= 0.0F) return;
    bool hovered{};
    bool held{};
    const ImGuiID id = window.GetID(kPluginWindowDragId.c_str());
    ImGui::KeepAliveID(id);
    const bool pressed = ImGui::ButtonBehavior(
        bounds, id, &hovered, &held,
        ImGuiButtonFlags_NoNavFocus | ImGuiButtonFlags_PressedOnClick);
    if (pressed) ImGui::StartMouseMovingWindow(&window);
}

bool DrawPluginWindowChrome(
    ImGuiWindow& window, const std::string_view title, int* const open,
    const ImGuiWindowFlags flags, PluginWindowChromeState& state) {
    const ImVec2 origin = window.Pos;
    const ImVec2 size = window.Size;
    ImDrawList* const draw_list = window.DrawList;
    const ImRect header(origin, Offset(origin, size.x, kPluginWindowHeaderHeight));
    const auto& theme = PlatformUiTheme();
    const bool collapsed = IsPluginWindowCollapsed(state);
    // The window body is glass, so the header is only a hairline under the
    // title rather than a band of its own. A collapsed window has no body to
    // separate from: its whole height is the header, so the hairline would land
    // on the rounded bottom edge of the pill and read as a stray line.
    if (!collapsed) {
        draw_list->AddLine(
            Offset(origin, 14.0F, kPluginWindowHeaderHeight - 1.0F),
            Offset(origin, size.x - 14.0F, kPluginWindowHeaderHeight - 1.0F),
            ToU32(ThemeColorWithAlpha(theme.text, 0.10F)));
    }

    const float close_x = size.x - kPluginWindowActionRightInset - kPluginWindowActionSize;
    const float pin_x = close_x - kPluginWindowActionGap - kPluginWindowActionSize;
    const float collapse_x = pin_x - kPluginWindowActionGap - kPluginWindowActionSize;
    const float title_width = (std::max)(0.0F, collapse_x - 20.0F);
    const std::size_t id_marker = title.find("###");
    const std::string visible_title = EllipsizeWindowTitle(
        id_marker == std::string_view::npos ? title : title.substr(0U, id_marker), title_width);
    draw_list->AddText(Offset(origin, kPluginWindowBodyPadding, 13.0F),
        ToU32(ThemeColor(theme.text)), visible_title.c_str());

    ImGui::PushClipRect(header.Min, header.Max, true);
    DrawPluginWindowDragRegion(window,
        ImRect(origin, Offset(origin, (std::max)(0.0F, collapse_x - 4.0F), kPluginWindowHeaderHeight)),
        (flags & ImGuiWindowFlags_NoMove) == 0);
    // A host-wide collapse owns the window height until the host is expanded
    // again. Do not turn that temporary state into a persistent manual collapse.
    const bool host_collapse_owns_state = state.host_collapsed;
    const bool collapse_enabled =
        (flags & ImGuiWindowFlags_NoCollapse) == 0 && !host_collapse_owns_state;
    const char* const collapse_tooltip = (flags & ImGuiWindowFlags_NoCollapse) != 0
        ? "This window cannot be collapsed"
        : host_collapse_owns_state
        ? "Expand the host interface first"
        : IsPluginWindowCollapsed(state) ? "Expand window" : "Collapse window";
    if (DrawPluginWindowChromeButton(window,
            ImRect(Offset(origin, collapse_x, 6.0F),
                Offset(origin, collapse_x + kPluginWindowActionSize, 6.0F + kPluginWindowActionSize)),
            kPluginWindowCollapseId.c_str(),
            IsPluginWindowCollapsed(state) ? PluginWindowChromeGlyph::ChevronUp
                                           : PluginWindowChromeGlyph::ChevronDown,
            collapse_tooltip,
            collapse_enabled)) {
        const bool was_collapsed = IsPluginWindowCollapsed(state);
        if (state.manually_collapsed) {
            state.manually_collapsed = false;
        } else {
            if (!was_collapsed) {
                state.auto_fit_after_expand = CapturePluginWindowExpandedSize(state, window);
            }
            state.manually_collapsed = true;
        }
        if (was_collapsed != IsPluginWindowCollapsed(state)) {
            SetPluginWindowSizeFromChromeState(window, state);
        }
    }
    if (DrawPluginWindowChromeButton(window,
            ImRect(Offset(origin, pin_x, 6.0F),
                Offset(origin, pin_x + kPluginWindowActionSize, 6.0F + kPluginWindowActionSize)),
            kPluginWindowPinId.c_str(), PluginWindowChromeGlyph::Pin,
            state.pinned ? "Remove from top" : "Keep above other plugin windows", true, state.pinned)) {
        state.pinned = !state.pinned;
        if (SynchronizePluginWindowHostCollapse(state, window)) {
            SetPluginWindowSizeFromChromeState(window, state);
        }
        if (state.pinned) ImGui::FocusWindow(&window);
    }
    if (DrawPluginWindowChromeButton(window,
            ImRect(Offset(origin, close_x, 6.0F),
                Offset(origin, close_x + kPluginWindowActionSize, 6.0F + kPluginWindowActionSize)),
            kPluginWindowCloseId.c_str(), PluginWindowChromeGlyph::Close,
            open != nullptr ? "Close window" : "This window cannot be closed", open != nullptr)) {
        *open = 0;
    }
    ImGui::PopClipRect();

    if (state.pinned) ImGui::BringWindowToDisplayFront(&window);
    return open == nullptr || *open != 0;
}

ImGuiWindow* CurrentHostWindow() noexcept {
    if (GImGui == nullptr) return nullptr;
    ImGuiWindow* const current = ImGui::GetCurrentWindow();
    if (current == nullptr) return nullptr;
    return current->RootWindow != nullptr ? current->RootWindow : current;
}

bool DrawWindowLockButton(ImGuiWindow& window, bool locked) {
    ImGuiContext& context = *GImGui;
    const ImGuiStyle& style = context.Style;
    const ImRect title_bar = window.TitleBarRect();
    const float size = context.FontSize;
    const ImVec2 minimum(
        title_bar.Min.x + style.FramePadding.x + size + style.ItemInnerSpacing.x,
        title_bar.Min.y + style.FramePadding.y);
    const ImRect bounds(minimum, ImVec2(minimum.x + size, minimum.y + size));
    bool hovered{};
    bool held{};
    const ImGuiID id = window.GetID("#HOST_WINDOW_LOCK");
    ImGui::PushClipRect(title_bar.Min, title_bar.Max, false);
    ImGui::KeepAliveID(id);
    const bool pressed = ImGui::ButtonBehavior(
        bounds, id, &hovered, &held,
        ImGuiButtonFlags_NoNavFocus | ImGuiButtonFlags_PressedOnClick);

    ImDrawList* draw_list = window.DrawList;
    if (hovered || held) {
        draw_list->AddRectFilled(
            bounds.Min, bounds.Max,
            ImGui::GetColorU32(held ? ImGuiCol_ButtonActive : ImGuiCol_ButtonHovered),
            style.FrameRounding);
    }
    const ImU32 color = ImGui::GetColorU32(
        locked ? ImGuiCol_CheckMark : ImGuiCol_TextDisabled);
    const float left = bounds.Min.x + size * 0.27F;
    const float right = bounds.Max.x - size * 0.27F;
    const float body_top = bounds.Min.y + size * 0.48F;
    const float bottom = bounds.Max.y - size * 0.18F;
    draw_list->AddRect(
        ImVec2(left, body_top), ImVec2(right, bottom), color, 1.0F, 0, 1.5F);
    const float shackle_right = locked ? right - size * 0.08F : right + size * 0.10F;
    draw_list->PathLineTo(ImVec2(left + size * 0.10F, body_top));
    draw_list->PathBezierCubicCurveTo(
        ImVec2(left + size * 0.10F, bounds.Min.y + size * 0.20F),
        ImVec2(shackle_right, bounds.Min.y + size * 0.20F),
        ImVec2(shackle_right, body_top));
    draw_list->PathStroke(color, 0, 1.5F);
    ImGui::PopClipRect();
    if (hovered) ImGui::SetTooltip(locked ? "Unlock this window" : "Lock this window open");
    return pressed;
}

std::string Copy(abi::StringViewV1 value) {
    return value.data == nullptr ? std::string{} : std::string(value.data, value.size);
}

bool IsExternalHttpUrl(const std::string_view value) noexcept {
    constexpr std::string_view kHttpPrefix = "http://";
    constexpr std::string_view kHttpsPrefix = "https://";
    return (value.size() > kHttpPrefix.size() && value.starts_with(kHttpPrefix)) ||
        (value.size() > kHttpsPrefix.size() && value.starts_with(kHttpsPrefix));
}

bool QueueExternalUrl(std::string value) noexcept {
    if (!IsExternalHttpUrl(value)) return false;
    try {
        std::scoped_lock lock(g_external_url_mutex);
        g_pending_external_url = std::move(value);
        return true;
    } catch (...) {
        return false;
    }
}

void ABC_CALL SetNextWindowSize(void*, float width, float height, std::uint32_t condition) {
    ImGui::SetNextWindowSize(ImVec2(width, height), static_cast<ImGuiCond>(condition));
}

class SmallCString final {
public:
    explicit SmallCString(abi::StringViewV1 value) {
        if (value.data == nullptr || value.size == 0) {
            inline_buf_[0] = '\0';
            ptr_ = inline_buf_;
            size_ = 0;
        } else if (value.size < sizeof(inline_buf_)) {
            std::memcpy(inline_buf_, value.data, value.size);
            inline_buf_[value.size] = '\0';
            ptr_ = inline_buf_;
            size_ = value.size;
        } else {
            heap_.assign(value.data, value.size);
            ptr_ = heap_.c_str();
            size_ = heap_.size();
        }
    }

    [[nodiscard]] const char* c_str() const noexcept { return ptr_; }
    [[nodiscard]] std::size_t size() const noexcept { return size_; }

private:
    char inline_buf_[256];
    std::string heap_;
    const char* ptr_{};
    std::size_t size_{};
};

int ABC_CALL BeginWindow(
    void*, abi::StringViewV1 title, int* open, std::uint32_t flags) {
    const ImVec2 requested_size =
        (GImGui->NextWindowData.HasFlags & ImGuiNextWindowDataFlags_HasSize) != 0
        ? GImGui->NextWindowData.SizeVal : ImVec2(0.0F, 0.0F);
    const std::string_view id = title.data == nullptr
        ? std::string_view{} : std::string_view(title.data, title.size);
    // The ABI title is counted, not necessarily NUL-terminated. Keep explicit
    // window IDs inline on the common path, preserving the full ID for long titles.
    std::string generated;
    if (id.find("###") == std::string_view::npos) {
        generated.reserve(id.size() * 2 + 3);
        generated.append(id).append("###").append(id);
    }
    const SmallCString explicit_title(generated.empty() ? title : abi::StringViewV1{});
    const std::string_view text = generated.empty()
        ? std::string_view(explicit_title.c_str(), explicit_title.size()) : std::string_view(generated);
    const bool management_shell = IsManagementShellTitle(text);
    const bool present = (flags & kPresentHostWindow) != 0;
    ImGuiWindowFlags window_flags = static_cast<ImGuiWindowFlags>(flags & ~kPresentHostWindow);
#if ABC_UI_WINDOW_MATERIAL_POLICY == 1
    const bool glass_body = (window_flags & ImGuiWindowFlags_NoBackground) == 0;
    if (glass_body && glass::Active()) window_flags |= ImGuiWindowFlags_NoBackground;
#endif
    ImGuiWindow* const existing = ImGui::FindWindowByName(text.data());
    ImVec2 auto_limit{FLT_MAX, FLT_MAX};
    float header_width = existing ? existing->SizeFull.x : 0.0F;
    if (!management_shell) {
        window_flags |= ImGuiWindowFlags_NoTitleBar | ImGuiWindowFlags_NoScrollbar |
            ImGuiWindowFlags_NoScrollWithMouse;
        const auto window_id = existing ? existing->ID : ImHashStr(text.data());
        auto& chrome = g_plugin_window_chrome[window_id];
        if (!g_all_hidden.load() && (g_apply_menu_state.Get() || !g_frame_menus_collapsed.Get()))
            chrome.presented = false;
        ImVec2 next_size = requested_size;
        bool apply_size = false;
        const auto* saved = !existing && !(window_flags & ImGuiWindowFlags_NoSavedSettings)
            ? ImGui::FindWindowSettingsByID(window_id) : nullptr;
        auto& next = GImGui->NextWindowData;
        const auto* viewport = ImGui::GetMainViewport();
        const ImVec2 limit{viewport->Size.x * 0.94F, viewport->Size.y * 0.92F};
        // A plugin can repeat a fixed size or minimum every frame. A minimum
        // larger than the display would push the centred title bar off screen.
        if (next.HasFlags & ImGuiNextWindowDataFlags_HasSizeConstraint) {
            auto& bounds = next.SizeConstraintRect;
            if (bounds.Min.x > viewport->Size.x) bounds.Min.x = bounds.Max.x = limit.x;
            if (bounds.Min.y > viewport->Size.y) bounds.Min.y = bounds.Max.y = limit.y;
            auto_limit = bounds.Max;
        }
        // Resolve the request before converting it into a viewport-fitted size.
        // Begin re-enables Appearing when the window skipped at least one frame.
        const bool accepts_size = (next.HasFlags & ImGuiNextWindowDataFlags_HasSize) &&
            (existing ? (existing->SetWindowSizeAllowFlags & next.SizeCond) != 0 ||
                (next.SizeCond == ImGuiCond_Appearing && existing->LastFrameActive < GImGui->FrameCount - 1)
                : !saved || next.SizeCond != ImGuiCond_FirstUseEver);
        const bool force_size = present && accepts_size;
        if (!present && accepts_size) {
            if (next.SizeVal.x > viewport->Size.x) next.SizeVal.x = limit.x;
            if (next.SizeVal.y > viewport->Size.y) next.SizeVal.y = limit.y;
        }
        if (existing == nullptr) {
            const float collapsed_height =
                (std::max)(kPluginWindowHeaderHeight, ImGui::GetStyle().WindowMinSize.y);
            if (saved != nullptr && saved->Size.y > 0 && saved->Size.y <= collapsed_height) {
                // Recover the expanded height before Begin clamps the header to the
                // plugin minimum. A first-use default must not replace the saved width.
                if (!accepts_size && saved->Size.x > collapsed_height) {
                    next_size.x = static_cast<float>(saved->Size.x);
                }
                apply_size = true;
            } else if (present && saved && !force_size && saved->Size.x > 0 && saved->Size.y > 0) {
                next_size = ImVec2(static_cast<float>(saved->Size.x), static_cast<float>(saved->Size.y));
            }
        }
        // Save the full body before fitting a header that collapses on this frame.
        const bool collapse_changed = existing && !present &&
            SynchronizePluginWindowHostCollapse(chrome, *existing);
        // Saved geometry may come from a larger display. For live windows
        // only refit on shrink, leaving explicit moves and drags alone.
        const auto previous = chrome.viewport_size;
        const bool has_viewport = viewport->Size.x > 0.0F && viewport->Size.y > 0.0F;
        if (has_viewport) chrome.viewport_size = viewport->Size;
        const bool can_fit = !present && (saved || (existing && GImGui->MovingWindow != existing)) &&
            !(next.HasFlags & ImGuiNextWindowDataFlags_HasPos);
        if (!can_fit) chrome.fit_after_expand = false;
        if (can_fit && has_viewport && (saved ||
            (chrome.fit_after_expand && !IsPluginWindowCollapsed(chrome)) ||
            previous.x > viewport->Size.x || previous.y > viewport->Size.y)) {
            auto edge = Offset(viewport->Pos, viewport->Size.x, viewport->Size.y);
            const auto pos = existing ? existing->Pos : ImVec2(saved->Pos.x, saved->Pos.y);
            const bool folded = existing && (IsPluginWindowCollapsed(chrome) || collapse_changed);
            // Use this frame's accepted dimensions. A zero axis is automatic,
            // so keep its measured extent until the child completes layout.
            auto size = existing ? existing->SizeFull : ImVec2(saved->Size.x, saved->Size.y);
            if (apply_size) {
                size = next_size;
            } else if (accepts_size) {
                if (next.SizeVal.x > 0.0F) size.x = next.SizeVal.x;
                if (next.SizeVal.y > 0.0F) size.y = next.SizeVal.y;
            }
            const bool header_only = IsPluginWindowCollapsed(chrome);
            chrome.fit_after_expand = folded ? header_only || PluginWindowNeedsAutoFitRecovery(chrome) :
                size.x <= 0.0F || size.y <= 0.0F || (existing && PluginWindowHasPendingAutoFit(*existing));
            if (folded) {
                if (chrome.expanded_size.x > viewport->Size.x) chrome.expanded_size.x = limit.x;
                if (chrome.expanded_size.y > viewport->Size.y) chrome.expanded_size.y = limit.y;
                if (header_only) {
                    // Only the title is visible. Keep its controls on screen without
                    // moving a panel whose body may be smaller when it reopens.
                    size = {existing->SizeFull.x > viewport->Size.x ? limit.x : existing->SizeFull.x,
                        kPluginWindowHeaderHeight};
                    const float available = edge.x - pos.x;
                    if (available >= 2 * kPluginWindowActionRightInset + 3 * kPluginWindowActionSize +
                            2 * kPluginWindowActionGap) {
                        size.x = (std::min)(size.x, available);
                    }
                } else {
                    if (accepts_size) {
                        if (next.SizeVal.x > 0) chrome.expanded_size.x = next.SizeVal.x;
                        if (next.SizeVal.y > 0) chrome.expanded_size.y = next.SizeVal.y;
                    }
                    size.x = chrome.expanded_size.x > 0 ? chrome.expanded_size.x : existing->SizeFull.x;
                    size.y = chrome.expanded_size.y > 0 ? chrome.expanded_size.y : existing->SizeFull.y;
                }
            }
            // The plugin's min/max constraints also apply to the restored body.
            if (!header_only && (next.HasFlags & ImGuiNextWindowDataFlags_HasSizeConstraint)) {
                const auto& bounds = next.SizeConstraintRect;
                size = ImClamp(size, bounds.Min, bounds.Max);
            }
            const bool right = pos.x + size.x > edge.x;
            bool bottom = pos.y + size.y > edge.y;
            // Keep a displaced panel above the live route bar when both fit.
            // An intentional drag over the bar still belongs to the plugin.
            if ((right || bottom) && size.y > 0 && g_navigation_bounds.Min.y - size.y >= viewport->Pos.y) {
                const float x = right ? edge.x - size.x : pos.x;
                const float y = bottom ? edge.y - size.y : pos.y;
                if (ImRect(x, y, x + size.x, y + size.y).Overlaps(g_navigation_bounds)) {
                    edge.y = g_navigation_bounds.Min.y;
                    bottom = true;
                }
            }
            if (folded) {
                if (header_only) header_width = size.x;
                if (right || bottom) {
                    ImGui::SetNextWindowPos({right ? edge.x - size.x : pos.x,
                        bottom ? edge.y - size.y : pos.y}, ImGuiCond_Always);
                }
            } else if (right || bottom) {
                // Anchor only the overflowing edges. Recentering a corner
                // window can steal clicks from the compact plugin list.
                ImGui::SetNextWindowPos({right ? edge.x : pos.x, bottom ? edge.y : pos.y},
                    ImGuiCond_Always, {right ? 1.0F : 0.0F, bottom ? 1.0F : 0.0F});
            }
            if (!folded && (!accepts_size || apply_size) && !(window_flags & ImGuiWindowFlags_AlwaysAutoResize) &&
                (size.x > viewport->Size.x || size.y > viewport->Size.y)) {
                next_size = {size.x > viewport->Size.x ? limit.x : size.x,
                    size.y > viewport->Size.y ? limit.y : size.y};
                apply_size = true;
            }
        }
        if (present) {
            // Resolve the pre-collapse size before fitting it to the current viewport.
            // The window may have been collapsed on a different display.
            if (existing && IsPluginWindowCollapsed(chrome)) {
                if (!force_size && (HasPluginWindowExpandedSize(chrome) || chrome.auto_fit_after_expand)) {
                    next_size = chrome.expanded_size;
                    apply_size = true;
                }
                chrome.auto_fit_recovery = !force_size && PluginWindowNeedsAutoFitRecovery(chrome);
                chrome.auto_fit_after_expand = false;
            } else if (existing && !force_size) {
                // Ignore consumed defaults even while one axis is still being measured.
                next_size = existing->SizeFull;
                if (existing->AutoFitFramesX > 0) next_size.x = 0.0F;
                if (existing->AutoFitFramesY > 0) next_size.y = 0.0F;
            }
            chrome.presented = true;
            chrome.manually_collapsed = false;
            ImGui::SetNextWindowFocus();
            chrome.center_after_fit = true;
            if (next_size.x > limit.x || next_size.y > limit.y) {
                next_size.x = (std::min)(next_size.x, limit.x);
                next_size.y = (std::min)(next_size.y, limit.y);
                apply_size = true;
            }
        }
        // The body child needs another layout pass before the root has its
        // measured size. Keep the pivot through that pass, without refocusing
        // the window or overriding a later drag or explicit position.
        if (chrome.center_after_fit) {
            if (present || (existing && existing->LastFrameActive == GImGui->FrameCount - 1 &&
                    GImGui->MovingWindow != existing && !(next.HasFlags & ImGuiNextWindowDataFlags_HasPos))) {
                ImGui::SetNextWindowPos(ImGui::GetMainViewport()->GetCenter(), ImGuiCond_Always, {0.5F, 0.5F});
            } else {
                chrome.center_after_fit = false;
            }
        }
        if (apply_size) ImGui::SetNextWindowSize(next_size, ImGuiCond_Always);
        if (window_flags & ImGuiWindowFlags_AlwaysAutoResize) {
            // A fixed dimension takes precedence over automatic sizing on that axis.
            const auto padding = ImGui::GetStyle().DisplaySafeAreaPadding;
            const bool fixed = (next.HasFlags & ImGuiNextWindowDataFlags_HasSize) && next.SizeCond == ImGuiCond_Always;
            auto_limit.x = fixed && next.SizeVal.x > 0.0F ? 0.0F :
                (std::min)(auto_limit.x, viewport->WorkSize.x - 2.0F * padding.x);
            auto_limit.y = fixed && next.SizeVal.y > 0.0F ? 0.0F :
                (std::min)(auto_limit.y, viewport->WorkSize.y - 2.0F * padding.y);
        }
        if (chrome.presented && g_all_hidden.load()) g_presented_window.store(true);
        if (existing != nullptr) {
            if (present) SynchronizePluginWindowHostCollapse(chrome, *existing);
            if (IsPluginWindowCollapsed(chrome) ||
                (collapse_changed &&
                    (HasPluginWindowExpandedSize(chrome) || chrome.auto_fit_after_expand))) {
                SetNextPluginWindowSizeFromChromeState(header_width, chrome);
            }
        }
    }
    if ((window_flags & ImGuiWindowFlags_NoTitleBar) != 0 && existing != nullptr &&
        existing->Collapsed) {
        ImGui::SetWindowCollapsed(existing, false, ImGuiCond_Always);
    }
    bool visible = open == nullptr || *open != 0;
    if (!management_shell) {
        // A plugin window is a floating body of its own, so it keeps an opaque
        // surface. The themed surface tokens are transparent while a background
        // image is active -- the shell paints its own veil instead -- and using
        // one here would leave the window with no background at all.
        // With the glass renderer installed the body is drawn by the renderer
        // under the window, so the fill stays empty.
#if ABC_UI_WINDOW_MATERIAL_POLICY == 1
        ImGui::PushStyleColor(ImGuiCol_WindowBg, ThemeColor(PlatformUiSurfaceColor()));
#else
        const PlatformUiColor surface = PlatformUiSurfaceColor();
        ImGui::PushStyleColor(ImGuiCol_WindowBg, glass::Active()
            ? ImVec4(surface.red, surface.green, surface.blue, 0.0F)
            : ThemeColor(surface));
#endif
        ImGui::PushStyleVar(
            ImGuiStyleVar_WindowPadding, ImVec2(kPluginWindowBodyPadding, kPluginWindowBodyPadding));
    }
    const bool result = ImGui::Begin(text.data(), open == nullptr ? nullptr : &visible, window_flags);
    if (!management_shell) {
        ImGui::PopStyleVar();
        ImGui::PopStyleColor();
    }
#if ABC_UI_WINDOW_MATERIAL_POLICY == 1
    if (glass_body) {
        glass::SurfaceOptions body;
        body.rounding = ImGui::GetStyle().WindowRounding;
        body.scale = ImGui::GetIO().FontGlobalScale;
        body.clip = false;
        body.deep_backdrop = !management_shell;
        body.face_blur = management_shell ? 1.0F : 2.0F;
        if (!management_shell) body.rim_blur = 1.7F;
        body.tint_strength = glass::DarkAppearance() ? 0.62F : 0.52F;
        glass::RegisterWindowSurface(body);
    }
#else
    if (!management_shell) {
        glass::SurfaceOptions body;
        body.variant = glass::Variant::Regular;
        body.rounding = ImGui::GetStyle().WindowRounding;
        body.clip = false;
        // A plugin window floats on the game frame itself: no themed veil stands
        // between its face and a moving scene, so it asks for the deep backdrop
        // and the heavy face, and carries slightly more of the palette than the
        // shell's own surfaces do. A label has to stay readable against the
        // scene, and a light blur leaves its silhouettes running through the text.
        body.face_blur = 2.0F;
        // The rim stays nearly as soft as the face: the shipped clamp samples a
        // much sharper copy along the bevel, which over a deep face drew a hard
        // ring inside the window -- the outer glass and the blurred body read as
        // two materials meeting at an edge instead of one pane.
        body.rim_blur = 1.7F;
        body.deep_backdrop = true;
        body.tint_strength = glass::DarkAppearance() ? 0.62F : 0.52F;
        glass::RegisterWindowSurface(body);
    }
#endif
    g_host_ui_window_scopes.Get().emplace_back();
    if (open != nullptr) *open = visible ? 1 : 0;
    const bool window_available = UpdateHostUiWindowState();
    if (management_shell || !result || !window_available || (open != nullptr && *open == 0)) {
        return result && window_available && (open == nullptr || *open != 0) ? 1 : 0;
    }

    ImGuiWindow* const window = ImGui::GetCurrentWindow();
    if (window == nullptr) return 0;
    PluginWindowChromeState& chrome = g_plugin_window_chrome[window->ID];
    const bool collapse_changed = SynchronizePluginWindowHostCollapse(chrome, *window);
    if (collapse_changed) SetPluginWindowSizeFromChromeState(*window, chrome);
    const bool body_auto_fit_pending = chrome.body_auto_fit_frames_x > 0 ||
        chrome.body_auto_fit_frames_y > 0;
    const bool auto_fit_pending = PluginWindowHasPendingAutoFit(*window) || body_auto_fit_pending;
    if (!auto_fit_pending || IsPluginWindowCollapsed(chrome)) chrome.center_after_fit = false;
    if (!IsPluginWindowCollapsed(chrome) && !auto_fit_pending &&
        window->SizeFull.y <= kPluginWindowHeaderHeight) {
        // Older settings may contain the custom collapsed size. FirstUseEver
        // cannot repair it because ImGui has already accepted that saved size.
        // Keep a usable width and remeasure only the lost axes when no explicit
        // initial size was supplied by the plugin.
        ImGui::SetWindowSize(window,
            ImVec2(window->SizeFull.x > kPluginWindowHeaderHeight
                    ? window->SizeFull.x : requested_size.x,
                requested_size.y),
            ImGuiCond_Always);
        chrome.auto_fit_recovery = true;
    }
    if (!IsPluginWindowCollapsed(chrome) && !auto_fit_pending &&
        window->SizeFull.y > kPluginWindowHeaderHeight) {
        static_cast<void>(CapturePluginWindowExpandedSize(chrome, *window));
        chrome.auto_fit_recovery = false;
    }
    const bool open_after_header = DrawPluginWindowChrome(*window, text, open, window_flags, chrome);
    if (open != nullptr) *open = open_after_header ? 1 : 0;
    if (!open_after_header || IsPluginWindowCollapsed(chrome)) {
        chrome.body_auto_fit_frames_x = 0;
        chrome.body_auto_fit_frames_y = 0;
        return 0;
    }
    ImGui::SetCursorPos(ImVec2(kPluginWindowBodyPadding, kPluginWindowHeaderHeight));
    const bool root_auto_fit_x = window->AutoFitFramesX > 0;
    const bool root_auto_fit_y = window->AutoFitFramesY > 0;
    const bool root_always_auto_resize =
        (window->Flags & ImGuiWindowFlags_AlwaysAutoResize) != 0;
    if (root_auto_fit_x && chrome.body_auto_fit_frames_x == 0) {
        chrome.body_auto_fit_frames_x = 2;
    }
    if (root_auto_fit_y && chrome.body_auto_fit_frames_y == 0) {
        chrome.body_auto_fit_frames_y = 2;
    }
    const bool body_auto_fit_x = (root_always_auto_resize && auto_limit.x > 0.0F) || root_auto_fit_x ||
        chrome.body_auto_fit_frames_x > 0;
    const bool body_auto_fit_y = (root_always_auto_resize && auto_limit.y > 0.0F) || root_auto_fit_y ||
        chrome.body_auto_fit_frames_y > 0;
    ImGuiChildFlags body_flags = ImGuiChildFlags_AlwaysUseWindowPadding;
    if (body_auto_fit_x) body_flags |= ImGuiChildFlags_AutoResizeX;
    if (body_auto_fit_y) body_flags |= ImGuiChildFlags_AutoResizeY;
    // The root has no scrollbars. A wider child would report unreachable
    // space to right-aligned controls and hide the vertical scrollbar.
    if (root_always_auto_resize && (auto_limit.x > 0.0F || auto_limit.y > 0.0F)) {
        const float width = auto_limit.x > 0.0F ?
            (std::max)(1.0F, auto_limit.x - 2.0F * kPluginWindowBodyPadding) : FLT_MAX;
        const float height = auto_limit.y > 0.0F ?
            (std::max)(1.0F, auto_limit.y - kPluginWindowHeaderHeight - kPluginWindowBodyPadding) : FLT_MAX;
        ImGui::SetNextWindowSizeConstraints({0.0F, 0.0F}, {width, height});
    }
    ImGui::PushStyleVar(
        ImGuiStyleVar_WindowPadding, ImVec2(0.0F, kPluginWindowBodyPadding));
    const bool body_visible = ImGui::BeginChild(
        kPluginWindowBodyId.c_str(), ImVec2(0.0F, 0.0F),
        body_flags, ABC_UI_WINDOW_MATERIAL_POLICY == 1
            ? ImGuiWindowFlags_NoBackground : ImGuiWindowFlags_None);
    ImGui::PopStyleVar();
    g_host_ui_window_scopes.Get().back().plugin_body_child_open = true;
    g_host_ui_window_scopes.Get().back().plugin_body_window = ImGui::GetCurrentWindow();
    if (chrome.body_auto_fit_frames_x > 0) {
        --chrome.body_auto_fit_frames_x;
        if (window->AutoFitFramesX == 0) window->AutoFitFramesX = 1;
    }
    if (chrome.body_auto_fit_frames_y > 0) {
        --chrome.body_auto_fit_frames_y;
        if (window->AutoFitFramesY == 0) window->AutoFitFramesY = 1;
    }
    return body_visible ? 1 : 0;
}

void ABC_CALL EndWindow(void*) {
    bool plugin_body_child_open{};
    if (!g_host_ui_window_scopes.Get().empty()) {
        plugin_body_child_open =
            g_host_ui_window_scopes.Get().back().plugin_body_child_open;
        g_host_ui_window_scopes.Get().pop_back();
    }
    if (plugin_body_child_open) ImGui::EndChild();
    ImGuiWindow* const window = ImGui::GetCurrentWindow();
    const auto chrome = g_plugin_window_chrome.find(window->ID);
    if (chrome != g_plugin_window_chrome.end() &&
        IsPluginWindowCollapsed(chrome->second) &&
        (window->Flags & ImGuiWindowFlags_NoSavedSettings) == 0) {
        // Native collapsed windows retain SizeFull. Our custom chrome instead
        // shrinks SizeFull to the header, so snapshot the expanded dimensions
        // and exclude that temporary geometry from ImGui's settings writer.
        ImGuiWindowSettings* settings = ImGui::FindWindowSettingsByWindow(window);
        if (settings == nullptr) {
            settings = ImGui::CreateNewWindowSettings(window->Name);
            window->SettingsOffset = GImGui->SettingsWindows.offset_from_ptr(settings);
        }
        settings->Pos = ImVec2ih(window->Pos);
        settings->Size = ImVec2ih(chrome->second.expanded_size);
        settings->Collapsed = false;
        window->Flags |= ImGuiWindowFlags_NoSavedSettings;
    }
    ImGui::End();
}

void ABC_CALL Text(void*, abi::StringViewV1 value) {
    if (value.data == nullptr || value.size == 0) {
        ImGui::TextUnformatted("", "");
        return;
    }
    ImGui::TextUnformatted(value.data, value.data + value.size);
}

void ABC_CALL TextWrapped(void*, abi::StringViewV1 value) {
    const SmallCString text(value);
    ImGui::TextWrapped("%s", text.c_str());
}

// A plugin names its button widths in fixed pixels while the host scales the
// font and the frame padding with the interface scale. Once the label stops
// fitting inside the requested width, ImGui gives up on centring it: it pins the
// text to the left padding and clips the overhang against the frame, so a reset
// chip that reads centred at 100% reads left-aligned and cut off at 150%. A
// width is therefore a floor for plugin buttons -- never less than the label it
// has to show. A non-positive width already means auto-size or fill-the-row.
ImVec2 PluginButtonSize(
    const char* text, const float width, const float height) {
    if (!(width > 0.0F)) return ImVec2(width, height);
    const ImVec2 label_size = ImGui::CalcTextSize(text, nullptr, true);
    const float required = label_size.x + ImGui::GetStyle().FramePadding.x * 2.0F;
    return ImVec2(width > required ? width : required, height);
}

int ABC_CALL Button(
    void*, abi::StringViewV1 label, float width, float height) {
    const SmallCString text(label);
    return ImGui::Button(text.c_str(), PluginButtonSize(text.c_str(), width, height)) ? 1 : 0;
}

int ABC_CALL ButtonEnabled(
    void*, abi::StringViewV1 label, float width, float height, int enabled) {
    const SmallCString text(label);
    ImGui::BeginDisabled(enabled == 0);
    const bool pressed =
        ImGui::Button(text.c_str(), PluginButtonSize(text.c_str(), width, height));
    ImGui::EndDisabled();
    return enabled != 0 && pressed ? 1 : 0;
}

int ABC_CALL ButtonSelected(
    void*, abi::StringViewV1 label, float width, float height,
    int selected, int enabled) {
    const SmallCString text(label);
    const char* const visible_end = ImGui::FindRenderedTextEnd(text.c_str());
    const auto& style = ImGui::GetStyle();
    const float natural_width = ImGui::CalcTextSize(text.c_str(),visible_end).x + style.FramePadding.x*2;
    const float resolved_width = ImGui::CalcItemSize(ImVec2(width,height),natural_width,ImGui::GetFrameHeight()).x;
    const float wrap_width = (std::max)(1.0F,resolved_width-style.FramePadding.x*2);
    std::string wrapped;
    for (const char* cursor = text.c_str(); cursor < visible_end;) {
        const char* end = ImGui::GetFont()->CalcWordWrapPositionA(
            ImGui::GetFontSize()/ImGui::GetFont()->FontSize,cursor,visible_end,wrap_width);
        // ImGui may force one byte of progress when even the first glyph is too wide.
        if (end == cursor || (end < visible_end && (static_cast<unsigned char>(*end) & 0xc0U) == 0x80U)) {
            unsigned int character{};
            end = cursor + (std::max)(1, ImTextCharFromUtf8(&character, cursor, visible_end));
        }
        wrapped.append(cursor,end);
        cursor = end;
        while (cursor < visible_end && (*cursor == ' ' || *cursor == '\t')) ++cursor;
        if (cursor < visible_end && *cursor == '\n') ++cursor;
        if (cursor < visible_end) wrapped.push_back('\n');
    }
    // Preserve the original ID when wrapping or changing selection state.
    wrapped += "###";
    wrapped.append(text.c_str(), text.size());
    if (selected != 0) {
        const auto& theme = PlatformUiTheme();
        ImGui::PushStyleColor(ImGuiCol_Button,ThemeColor(theme.accent));
        ImGui::PushStyleColor(ImGuiCol_ButtonHovered,ThemeColor(theme.accent_hovered));
        ImGui::PushStyleColor(ImGuiCol_ButtonActive,ThemeColor(theme.accent_active));
        ImGui::PushStyleColor(ImGuiCol_Text,ThemeColor(theme.inverse_text));
    }
    ImGui::BeginDisabled(enabled == 0);
    const bool pressed = ImGui::Button(wrapped.c_str(),ImVec2(resolved_width,height));
    ImGui::EndDisabled();
    if (selected != 0) ImGui::PopStyleColor(4);
    return enabled != 0 && pressed ? 1 : 0;
}

#if ABC_SDK_UI_HAS_BUTTON_OVER_LAST_ITEM
int ABC_CALL ButtonOverLastItem(void*, abi::StringViewV1 label) {
    if (!ImGui::GetCurrentContext() || !label.data || !label.size) return 0;
    ImGuiWindow* const window = ImGui::GetCurrentWindow();
    if (window->SkipItems) return 0;
    const ImRect bounds(ImGui::GetItemRectMin(), ImGui::GetItemRectMax());
    const ImGuiID id = window->GetID(label.data, label.data + label.size);
    if (!ImGui::ItemAdd(bounds, id, nullptr, ImGuiItemFlags_NoNav)) return 0;
    bool hovered{}, held{};
    return ImGui::ButtonBehavior(bounds, id, &hovered, &held,
        ImGuiButtonFlags_NoNavFocus | ImGuiButtonFlags_PressedOnClick) ? 1 : 0;
}

#endif

void ABC_CALL SameLine(
    void*, const float offset_from_start_x, const float spacing) {
    if (!std::isfinite(offset_from_start_x) || !std::isfinite(spacing)) return;
    ImGui::SameLine(offset_from_start_x, spacing);
}

void ABC_CALL SetCursorPosX(void*, const float local_x) {
    if (!std::isfinite(local_x)) return;
    ImGui::SetCursorPosX(local_x);
}

int ABC_CALL TextLink(
    void*, abi::StringViewV1 label, abi::StringViewV1 url) {
    try {
        const std::string destination = Copy(url);
        if (!IsExternalHttpUrl(destination)) return 0;
        const SmallCString text(label);
        return ImGui::TextLink(text.c_str()) && QueueExternalUrl(destination) ? 1 : 0;
    } catch (...) {
        return 0;
    }
}

ImGuiTabBarFlags ToImGuiTabBarFlags(const std::uint32_t flags) noexcept {
    ImGuiTabBarFlags result = ImGuiTabBarFlags_None;
    if ((flags & abi::kUI_TAB_BAR_V1_REORDERABLE) != 0) {
        result |= ImGuiTabBarFlags_Reorderable;
    }
    if ((flags & abi::kUI_TAB_BAR_V1_AUTO_SELECT_NEW_TABS) != 0) {
        result |= ImGuiTabBarFlags_AutoSelectNewTabs;
    }
    if ((flags & abi::kUI_TAB_BAR_V1_NO_TAB_LIST_SCROLLING_BUTTONS) != 0) {
        result |= ImGuiTabBarFlags_NoTabListScrollingButtons;
    }
    if ((flags & abi::kUI_TAB_BAR_V1_NO_TOOLTIP) != 0) {
        result |= ImGuiTabBarFlags_NoTooltip;
    }
    if ((flags & abi::kUI_TAB_BAR_V1_FITTING_POLICY_RESIZE_DOWN) != 0) {
        result |= ImGuiTabBarFlags_FittingPolicyResizeDown;
    } else if ((flags & abi::kUI_TAB_BAR_V1_FITTING_POLICY_SCROLL) != 0) {
        result |= ImGuiTabBarFlags_FittingPolicyScroll;
    }
    return result;
}

ImGuiTabItemFlags ToImGuiTabItemFlags(const std::uint32_t flags) noexcept {
    ImGuiTabItemFlags result = ImGuiTabItemFlags_None;
    if ((flags & abi::kUI_TAB_ITEM_V1_UNSAVED_DOCUMENT) != 0) {
        result |= ImGuiTabItemFlags_UnsavedDocument;
    }
    if ((flags & abi::kUI_TAB_ITEM_V1_SET_SELECTED) != 0) {
        result |= ImGuiTabItemFlags_SetSelected;
    }
    if ((flags & abi::kUI_TAB_ITEM_V1_NO_CLOSE_WITH_MIDDLE_MOUSE_BUTTON) != 0) {
        result |= ImGuiTabItemFlags_NoCloseWithMiddleMouseButton;
    }
    if ((flags & abi::kUI_TAB_ITEM_V1_NO_PUSH_ID) != 0) {
        result |= ImGuiTabItemFlags_NoPushId;
    }
    if ((flags & abi::kUI_TAB_ITEM_V1_NO_TOOLTIP) != 0) {
        result |= ImGuiTabItemFlags_NoTooltip;
    }
    return result;
}

int ABC_CALL BeginTabBar(
    void*, abi::StringViewV1 id, const std::uint32_t flags) {
    const SmallCString text(id);
    return glass::BeginTabBar(text.c_str(), ToImGuiTabBarFlags(flags)) ? 1 : 0;
}

int ABC_CALL BeginTabItem(
    void*, abi::StringViewV1 label, int* open, const std::uint32_t flags,
    const int enabled) {
    const SmallCString text(label);
    bool visible = open == nullptr || *open != 0;
    if (enabled == 0) ImGui::BeginDisabled();
    const bool result = ImGui::BeginTabItem(
        text.c_str(), open == nullptr ? nullptr : &visible, ToImGuiTabItemFlags(flags));
    if (enabled == 0) {
        ImGui::EndDisabled();
        if (result) ImGui::EndTabItem();
        if (open != nullptr) *open = visible ? 1 : 0;
        return 0;
    }
    if (open != nullptr) *open = visible ? 1 : 0;
    return result ? 1 : 0;
}

void ABC_CALL EndTabItem(void*) { ImGui::EndTabItem(); }

void ABC_CALL EndTabBar(void*) { glass::EndTabBar(); }

int ABC_CALL Checkbox(void*, abi::StringViewV1 label, int* value) {
    if (value == nullptr) return 0;
    const SmallCString text(label);
    bool checked = *value != 0;
    const bool changed = glass::Switch(text.c_str(), &checked);
    *value = checked ? 1 : 0;
    return changed ? 1 : 0;
}

int ABC_CALL CheckboxSquare(void*, abi::StringViewV1 label, int* value) {
    if (value == nullptr) return 0;
    const SmallCString text(label);
    bool checked = *value != 0;
    const bool changed = ImGui::Checkbox(text.c_str(), &checked);
    *value = checked ? 1 : 0;
    return changed ? 1 : 0;
}

int ABC_CALL SliderFloat(
    void*, abi::StringViewV1 label, float* value, float minimum, float maximum) {
    if (value == nullptr || !std::isfinite(minimum) || !std::isfinite(maximum) ||
        minimum >= maximum) return 0;
    const SmallCString text(label);
    return glass::SliderFloat(text.c_str(), value, minimum, maximum) ? 1 : 0;
}

int ABC_CALL SliderFloatEnabled(
    void*, abi::StringViewV1 label, float* value,
    float minimum, float maximum, int enabled) {
    if (value == nullptr || !std::isfinite(minimum) || !std::isfinite(maximum) ||
        minimum >= maximum) return 0;
    const SmallCString text(label);
    ImGui::BeginDisabled(enabled == 0);
    const bool changed = glass::SliderFloat(text.c_str(), value, minimum, maximum);
    ImGui::EndDisabled();
    return enabled != 0 && changed ? 1 : 0;
}

bool EditUInt32(const char* label, std::uint32_t& value) {
    // InputScalar parses through %u, which can wrap before the host sees the number.
    char buffer[64];
    ImFormatString(buffer, sizeof(buffer), "%u", value);
    if (!ImGui::InputText(label, buffer, sizeof(buffer), ImGuiInputTextFlags_AutoSelectAll)) return false;

    ImStrTrimBlanks(buffer);
    std::string_view digits(buffer);
    if (digits.starts_with('+')) digits.remove_prefix(1);
    std::uint32_t next{};
    const auto end = digits.data() + digits.size();
    const auto parsed = std::from_chars(digits.data(), end, next);
    if (parsed.ec != std::errc{} || parsed.ptr != end || next == value) return false;
    value = next;
    return true;
}

int ABC_CALL InputUInt32(
    void*, abi::StringViewV1 label, std::uint32_t* value,
    std::uint32_t step, std::uint32_t step_fast) {
    if (value == nullptr) return 0;
    const SmallCString text(label);
    if (step == 0U) return EditUInt32(text.c_str(), *value) ? 1 : 0;

    const auto& style = ImGui::GetStyle();
    const float size = ImGui::GetFrameHeight();
    const float gap = style.ItemInnerSpacing.x;
    ImGui::BeginGroup();
    ImGui::PushID(text.c_str());
    ImGui::SetNextItemWidth((std::max)(1.0F, ImGui::CalcItemWidth() - 2.0F * (size + gap)));
    // InputText can replay an edit the plugin rejected when a step button takes focus.
    const ImU32 step_base = *value;
    bool changed = EditUInt32("", *value);

    const ImU32 delta = ImGui::GetIO().KeyCtrl && step_fast != 0U ? step_fast : step;
    ImGui::PushStyleVar(ImGuiStyleVar_FramePadding, ImVec2(style.FramePadding.y, style.FramePadding.y));
    ImGui::PushItemFlag(ImGuiItemFlags_ButtonRepeat, true);
    for (const char* op : {"-", "+"}) {
        ImGui::SameLine(0.0F, gap);
        if (ImGui::Button(op, ImVec2(size, size))) {
            ImGui::DataTypeApplyOp(ImGuiDataType_U32, *op, value, &step_base, &delta);
            changed = *value != step_base;
        }
    }
    ImGui::PopItemFlag();
    ImGui::PopStyleVar();
    const char* const visible_end = ImGui::FindRenderedTextEnd(text.c_str());
    if (visible_end != text.c_str()) {
        ImGui::SameLine(0.0F, gap);
        ImGui::TextUnformatted(text.c_str(), visible_end);
    }
    ImGui::PopID();
    ImGui::EndGroup();
    if (changed) ImGui::MarkItemEdited(ImGui::GetItemID());
    return changed ? 1 : 0;
}

void ABC_CALL SetNextItemWidth(void*, float width) {
    ImGui::SetNextItemWidth(width);
}

int ABC_CALL InputDouble(
    void*, abi::StringViewV1 label, double* value, double step, double step_fast) {
    if (value == nullptr) return 0;
    const SmallCString text(label);
    return ImGui::InputDouble(text.c_str(), value, step, step_fast, "%.17g") ? 1 : 0;
}

int DigitInputFilter(ImGuiInputTextCallbackData* data) {
    if (data == nullptr || data->EventChar == 0) return 0;
    return data->EventChar >= static_cast<ImWchar>('0') &&
            data->EventChar <= static_cast<ImWchar>('9')
        ? 0 : 1;
}

int ABC_CALL InputText(
    void*, abi::StringViewV1 label, char* buffer,
    std::size_t buffer_capacity, std::uint32_t flags) {
    constexpr std::uint32_t kKnownFlags =
        abi::kUI_TEXT_INPUT_V1_DIGITS | abi::kUI_TEXT_INPUT_V1_PASSWORD;
    if (buffer == nullptr || buffer_capacity == 0 ||
        (flags & ~kKnownFlags) != 0 ||
        std::find(buffer, buffer + buffer_capacity, '\0') == buffer + buffer_capacity) {
        return 0;
    }
    const SmallCString text(label);
    ImGuiInputTextFlags imgui_flags = ImGuiInputTextFlags_None;
    ImGuiInputTextCallback callback{};
    if ((flags & abi::kUI_TEXT_INPUT_V1_DIGITS) != 0) {
        imgui_flags |= ImGuiInputTextFlags_CallbackCharFilter;
        callback = DigitInputFilter;
    }
    if ((flags & abi::kUI_TEXT_INPUT_V1_PASSWORD) != 0) {
        imgui_flags |= ImGuiInputTextFlags_Password;
    }
    return ImGui::InputText(
        text.c_str(), buffer, buffer_capacity, imgui_flags, callback) ? 1 : 0;
}

int ABC_CALL DeveloperModeEnabled(void*) {
    return g_developer_mode.load() ? 1 : 0;
}

int ABC_CALL ColorEdit4(void*, abi::StringViewV1 label, float rgba[4]) {
    if (rgba == nullptr) return 0;
    const SmallCString text(label);
    return ImGui::ColorEdit4(text.c_str(), rgba) ? 1 : 0;
}

void ABC_CALL Separator(void*) { ImGui::Separator(); }

int ABC_CALL BeginChild(
    void*, abi::StringViewV1 id, float width, float height, std::uint32_t flags) {
    const SmallCString text(id);
    return ImGui::BeginChild(
        text.c_str(), ImVec2(width, height), static_cast<ImGuiChildFlags>(flags)) ? 1 : 0;
}

int ABC_CALL BeginChildAutoFitY(
    void*, abi::StringViewV1 id, float width, float max_height) {
    const SmallCString text(id);
    const float available_height = ImGui::GetContentRegionAvail().y;
    float height_limit = std::isfinite(available_height)
        ? (std::max)(1.0F, available_height) : 1.0F;
    if (std::isfinite(max_height) && max_height > 0.0F) {
        height_limit = (std::min)(height_limit, max_height);
    }
    ImGui::SetNextWindowSizeConstraints(
        ImVec2(1.0F, 1.0F),
        ImVec2((std::numeric_limits<float>::max)(), height_limit));
    return ImGui::BeginChild(
        text.c_str(), ImVec2(width, 0.0F),
        ImGuiChildFlags_Borders | ImGuiChildFlags_AutoResizeY) ? 1 : 0;
}

void ABC_CALL EndChild(void*) { ImGui::EndChild(); }

int ABC_CALL BeginTable(
    void*, abi::StringViewV1 id, std::int32_t columns, std::uint32_t flags,
    float outer_width, float outer_height) {
    constexpr std::uint32_t kKnownFlags =
        abi::kUI_TABLE_V1_SIZING_FIXED_FIT |
        abi::kUI_TABLE_V1_SIZING_STRETCH_PROP;
    if (columns <= 0 || (flags & ~kKnownFlags) != 0 ||
        (flags & kKnownFlags) == kKnownFlags) return 0;
    const SmallCString text(id);
    ImGuiTableFlags imgui_flags = ImGuiTableFlags_None;
    if ((flags & abi::kUI_TABLE_V1_SIZING_FIXED_FIT) != 0) {
        imgui_flags |= ImGuiTableFlags_SizingFixedFit;
    }
    if ((flags & abi::kUI_TABLE_V1_SIZING_STRETCH_PROP) != 0) {
        imgui_flags |= ImGuiTableFlags_SizingStretchProp;
    }
    return ImGui::BeginTable(
        text.c_str(), columns, imgui_flags,
        ImVec2(outer_width, outer_height)) ? 1 : 0;
}

void ABC_CALL TableNextRow(void*) { ImGui::TableNextRow(); }

int ABC_CALL TableNextColumn(void*) { return ImGui::TableNextColumn() ? 1 : 0; }

void ABC_CALL EndTable(void*) { ImGui::EndTable(); }

int ABC_CALL BeginMenu(void*, abi::StringViewV1 label, int enabled) {
    const SmallCString text(label);
    return ImGui::BeginMenu(text.c_str(), enabled != 0) ? 1 : 0;
}

void ABC_CALL EndMenu(void*) { ImGui::EndMenu(); }

void ABC_CALL OpenPopup(void*, abi::StringViewV1 id) {
    const SmallCString text(id);
    ImGui::OpenPopup(text.c_str());
}

int ABC_CALL BeginPopupModal(
    void*, abi::StringViewV1 id, int* open, std::uint32_t flags) {
    const SmallCString text(id);
    bool visible = open == nullptr || *open != 0;
    const int result = ImGui::BeginPopupModal(
        text.c_str(), open == nullptr ? nullptr : &visible, static_cast<ImGuiWindowFlags>(flags)) ? 1 : 0;
    if (open != nullptr) *open = visible ? 1 : 0;
    return result;
}

void ABC_CALL EndPopup(void*) { ImGui::EndPopup(); }

void ABC_CALL CloseCurrentPopup(void*) { ImGui::CloseCurrentPopup(); }

int ABC_CALL FilterMatch(
    void*, abi::StringViewV1 filter, abi::StringViewV1 value) {
    std::string needle = Copy(filter);
    const std::string_view haystack = value.data == nullptr
        ? std::string_view{} : std::string_view(value.data, value.size);
    if (needle.empty()) return 1;
    // Fold the query once; a catalog search compares it against every byte of
    // each path. Keep the same locale-aware byte matching without copying paths.
    for (char& byte : needle) {
        byte = static_cast<char>(std::tolower(static_cast<unsigned char>(byte)));
    }
    const auto equal_folded = [](const char left, const char right) {
        return std::tolower(static_cast<unsigned char>(left)) ==
            static_cast<unsigned char>(right);
    };
    const auto found = std::search(
        haystack.begin(), haystack.end(), needle.begin(), needle.end(), equal_folded);
    return found != haystack.end() ? 1 : 0;
}

std::uint32_t ABC_CALL FrameState(void*) {
    if (ImGui::GetCurrentContext() == nullptr) return abi::kUI_FRAME_V1_NONE;
    const ImGuiIO& io = ImGui::GetIO();
    std::uint32_t state = abi::kUI_FRAME_V1_NONE;
    if (ImGui::IsItemHovered()) state |= abi::kUI_FRAME_V1_ITEM_HOVERED;
    if (ImGui::IsWindowFocused()) state |= abi::kUI_FRAME_V1_WINDOW_FOCUSED;
    if (ImGui::IsItemActive()) state |= abi::kUI_FRAME_V1_ITEM_ACTIVE;
    if (io.WantCaptureMouse) state |= abi::kUI_FRAME_V1_WANT_CAPTURE_MOUSE;
    if (io.WantCaptureKeyboard) state |= abi::kUI_FRAME_V1_WANT_CAPTURE_KEYBOARD;
    if (io.WantTextInput) state |= abi::kUI_FRAME_V1_WANT_TEXT_INPUT;
    return state;
}

void ABC_CALL SetNextWindowSizeConstraints(
    void*, const float minimum_width, const float minimum_height,
    const float maximum_width, const float maximum_height) {
    const ImVec2 minimum((std::max)(0.0F, minimum_width), (std::max)(0.0F, minimum_height));
    const ImVec2 maximum(
        maximum_width > 0.0F ? maximum_width : FLT_MAX,
        maximum_height > 0.0F ? maximum_height : FLT_MAX);
    ImGui::SetNextWindowSizeConstraints(minimum, maximum);
}

void ABC_CALL GetWindowSize(void*, float* width, float* height) {
    if (width == nullptr || height == nullptr || ImGui::GetCurrentContext() == nullptr) return;
    ImVec2 size = ImGui::GetWindowSize();
    if (ImGuiWindow* const window = CurrentHostWindow()) {
        if (!g_host_ui_window_scopes.Get().empty() &&
            g_host_ui_window_scopes.Get().back().plugin_body_window ==
                ImGui::GetCurrentWindow()) {
            size = window->Size;
        }
        const auto found = IsManagementShellTitle(window->Name) ? g_plugin_window_chrome.end()
            : g_plugin_window_chrome.find(window->ID);
        if (found != g_plugin_window_chrome.end()) {
            PluginWindowChromeState& chrome = found->second;
            if (IsPluginWindowCollapsed(chrome)) {
                size = chrome.expanded_size;
            } else if (chrome.auto_fit_recovery) {
                if (PluginWindowHasPendingAutoFit(*window)) {
                    size = chrome.expanded_size;
                } else {
                    chrome.auto_fit_recovery = false;
                }
            }
        }
    }
    *width = size.x;
    *height = size.y;
}

bool Finite3(const double (&value)[3]) noexcept {
    return std::isfinite(value[0]) && std::isfinite(value[1]) && std::isfinite(value[2]);
}

struct ProjectedEntityBox {
    std::array<ImVec2, 8> corners{};
    float minimum_x{};
    float minimum_y{};
    float maximum_x{};
    float maximum_y{};
};

struct ProjectionFrameCache {
    ImGuiContext* context{};
    int frame{-1};
    ImVec2 display{};
    abi::EspCameraV1 camera{};
    std::array<double, 3> forward{};
    std::array<double, 3> right{};
    std::array<double, 3> up{};
    double focal{};
    bool camera_valid{};
    abi::EspEntityBoundsV1 bounds{};
    ProjectedEntityBox projected{};
    bool bounds_cached{};
    bool bounds_visible{};
};

ThreadLocalObject<ProjectionFrameCache> g_projection_cache;

bool Same3(const double (&left)[3], const double (&right)[3]) noexcept {
    return left[0] == right[0] && left[1] == right[1] && left[2] == right[2];
}

bool SameCamera(
    const abi::EspCameraV1& left, const abi::EspCameraV1& right) noexcept {
    return Same3(left.position, right.position) && Same3(left.rotation, right.rotation) &&
        left.horizontal_fov_degrees == right.horizontal_fov_degrees;
}

bool SameBounds(
    const abi::EspEntityBoundsV1& left,
    const abi::EspEntityBoundsV1& right) noexcept {
    return Same3(left.center, right.center) && Same3(left.extent, right.extent);
}

ProjectionFrameCache& PrepareProjectionFrame(const abi::EspCameraV1& camera) {
    ProjectionFrameCache& cache = g_projection_cache.Get();
    ImGuiContext* context = ImGui::GetCurrentContext();
    const int frame = ImGui::GetFrameCount();
    const ImVec2 display = ImGui::GetIO().DisplaySize;
    if (cache.context == context && cache.frame == frame && cache.display.x == display.x &&
        cache.display.y == display.y && SameCamera(cache.camera, camera)) {
        return cache;
    }

    cache = {};
    cache.context = context;
    cache.frame = frame;
    cache.display = display;
    cache.camera = camera;
    if (!Finite3(camera.position) || !Finite3(camera.rotation) ||
        !std::isfinite(camera.horizontal_fov_degrees) ||
        camera.horizontal_fov_degrees <= 5.0F || camera.horizontal_fov_degrees >= 175.0F ||
        !std::isfinite(display.x) || !std::isfinite(display.y) ||
        display.x <= 1.0F || display.y <= 1.0F) {
        return cache;
    }

    constexpr double kDegreesToRadians = 3.14159265358979323846 / 180.0;
    const double pitch = camera.rotation[0] * kDegreesToRadians;
    const double yaw = camera.rotation[1] * kDegreesToRadians;
    const double roll = camera.rotation[2] * kDegreesToRadians;
    const double cp = std::cos(pitch);
    const double sp = std::sin(pitch);
    const double cy = std::cos(yaw);
    const double sy = std::sin(yaw);
    const double cr = std::cos(roll);
    const double sr = std::sin(roll);
    cache.forward = {cp * cy, cp * sy, sp};
    cache.right = {sr * sp * cy - cr * sy, sr * sp * sy + cr * cy, -sr};
    cache.up = {-(cr * sp * cy + sr * sy), cy * sr - cr * sp * sy, cr * cp};
    cache.focal = static_cast<double>(display.x) * 0.5 /
        std::tan(static_cast<double>(camera.horizontal_fov_degrees) *
                 kDegreesToRadians * 0.5);
    cache.camera_valid = std::isfinite(cache.focal);
    return cache;
}

const ProjectedEntityBox* ProjectEntityBox(
    const abi::EspCameraV1* camera, const abi::EspEntityBoundsV1* bounds) {
    if (camera == nullptr || camera->struct_size < sizeof(*camera) ||
        bounds == nullptr || bounds->struct_size < sizeof(*bounds) ||
        ImGui::GetCurrentContext() == nullptr || !Finite3(bounds->center) ||
        !Finite3(bounds->extent) ||
        bounds->extent[0] <= 0.0 || bounds->extent[1] <= 0.0 || bounds->extent[2] <= 0.0) {
        return nullptr;
    }

    ProjectionFrameCache& cache = PrepareProjectionFrame(*camera);
    if (!cache.camera_valid) return nullptr;
    if (cache.bounds_cached && SameBounds(cache.bounds, *bounds)) {
        return cache.bounds_visible ? &cache.projected : nullptr;
    }

    cache.bounds = *bounds;
    cache.bounds_cached = true;
    cache.bounds_visible = false;
    ProjectedEntityBox& projected = cache.projected;
    projected.minimum_x = (std::numeric_limits<float>::max)();
    projected.minimum_y = (std::numeric_limits<float>::max)();
    projected.maximum_x = (std::numeric_limits<float>::lowest)();
    projected.maximum_y = (std::numeric_limits<float>::lowest)();

    const std::array<double, 3> center_delta{
        bounds->center[0] - camera->position[0],
        bounds->center[1] - camera->position[1],
        bounds->center[2] - camera->position[2]};
    const auto dot = [&center_delta](const std::array<double, 3>& axis) {
        return center_delta[0] * axis[0] + center_delta[1] * axis[1] +
            center_delta[2] * axis[2];
    };
    const double center_depth = dot(cache.forward);
    const double center_right = dot(cache.right);
    const double center_up = dot(cache.up);
    const double near_radius =
        std::abs(cache.forward[0]) * bounds->extent[0] +
        std::abs(cache.forward[1]) * bounds->extent[1] +
        std::abs(cache.forward[2]) * bounds->extent[2];
    if (!std::isfinite(center_depth) || center_depth - near_radius <= 1.0) return nullptr;

    for (unsigned corner = 0; corner < 8; ++corner) {
        const double x = (corner & 1u) == 0 ? -bounds->extent[0] : bounds->extent[0];
        const double y = (corner & 2u) == 0 ? -bounds->extent[1] : bounds->extent[1];
        const double z = (corner & 4u) == 0 ? -bounds->extent[2] : bounds->extent[2];
        const double depth = center_depth + x * cache.forward[0] +
            y * cache.forward[1] + z * cache.forward[2];
        const double horizontal = center_right + x * cache.right[0] +
            y * cache.right[1] + z * cache.right[2];
        const double vertical = center_up + x * cache.up[0] +
            y * cache.up[1] + z * cache.up[2];
        const double screen_x = static_cast<double>(cache.display.x) * 0.5 +
            horizontal * cache.focal / depth;
        const double screen_y = static_cast<double>(cache.display.y) * 0.5 -
            vertical * cache.focal / depth;
        if (!std::isfinite(screen_x) || !std::isfinite(screen_y)) return nullptr;
        const ImVec2 point(static_cast<float>(screen_x), static_cast<float>(screen_y));
        projected.corners[corner] = point;
        projected.minimum_x = (std::min)(projected.minimum_x, point.x);
        projected.minimum_y = (std::min)(projected.minimum_y, point.y);
        projected.maximum_x = (std::max)(projected.maximum_x, point.x);
        projected.maximum_y = (std::max)(projected.maximum_y, point.y);
    }
    if (projected.maximum_x - projected.minimum_x < 1.0F ||
        projected.maximum_y - projected.minimum_y < 1.0F || projected.maximum_x < 0.0F ||
        projected.maximum_y < 0.0F || projected.minimum_x > cache.display.x ||
        projected.minimum_y > cache.display.y) {
        return nullptr;
    }
    cache.bounds_visible = true;
    return &projected;
}

bool ValidStyle(const abi::EspBoxStyleV1* style) noexcept {
    return style == nullptr || style->struct_size >= sizeof(*style);
}

float LineThickness(const abi::EspBoxStyleV1* style) noexcept {
    return style != nullptr && std::isfinite(style->thickness) && style->thickness > 0.0F
        ? style->thickness : 1.5F;
}

float OutlineThickness(const abi::EspBoxStyleV1* style) noexcept {
    return style != nullptr && std::isfinite(style->outline_thickness) &&
            style->outline_thickness > 0.0F
        ? style->outline_thickness : 1.0F;
}

int ABC_CALL DrawEntityBbox(
    void*, const abi::EspCameraV1* camera,
    const abi::EspEntityBoundsV1* bounds, const abi::EspBoxStyleV1* style) {
    if (!ValidStyle(style)) return 0;
    const ProjectedEntityBox* projected = ProjectEntityBox(camera, bounds);
    if (projected == nullptr) return 0;

    const std::uint32_t color = style == nullptr
        ? Rgba(80, 220, 120, 255) : style->color_rgba;
    const float thickness = LineThickness(style);
    const ImVec2 minimum(projected->minimum_x, projected->minimum_y);
    const ImVec2 maximum(projected->maximum_x, projected->maximum_y);
    ImDrawList* draw_list = ImGui::GetForegroundDrawList();
    if (style != nullptr && (style->flags & abi::kESP_BOX_V1_OUTLINE) != 0) {
        const float outline = OutlineThickness(style);
        draw_list->AddRect(
            minimum, maximum, style->outline_color_rgba, 0.0F, 0, thickness + outline * 2.0F);
    }
    draw_list->AddRect(minimum, maximum, color, 0.0F, 0, thickness);
    return 1;
}

int ABC_CALL DrawEntityBox3d(
    void*, const abi::EspCameraV1* camera,
    const abi::EspEntityBoundsV1* bounds, const abi::EspBoxStyleV1* style) {
    if (!ValidStyle(style)) return 0;
    const ProjectedEntityBox* projected = ProjectEntityBox(camera, bounds);
    if (projected == nullptr) return 0;

    constexpr std::array<std::array<unsigned, 2>, 12> edges{{
        {{0, 1}}, {{0, 2}}, {{0, 4}}, {{1, 3}}, {{1, 5}}, {{2, 3}},
        {{2, 6}}, {{3, 7}}, {{4, 5}}, {{4, 6}}, {{5, 7}}, {{6, 7}}}};
    const std::uint32_t color = style == nullptr
        ? Rgba(80, 220, 120, 255) : style->color_rgba;
    const float thickness = LineThickness(style);
    ImDrawList* draw_list = ImGui::GetForegroundDrawList();
    if (style != nullptr && (style->flags & abi::kESP_BOX_V1_OUTLINE) != 0) {
        const float outline_thickness = thickness + OutlineThickness(style) * 2.0F;
        for (const auto& edge : edges) {
            draw_list->AddLine(
                projected->corners[edge[0]], projected->corners[edge[1]], style->outline_color_rgba,
                outline_thickness);
        }
    }
    for (const auto& edge : edges) {
        draw_list->AddLine(
            projected->corners[edge[0]], projected->corners[edge[1]], color, thickness);
    }
    return 1;
}

int ABC_CALL DrawEntityLabel(
    void*, const abi::EspCameraV1* camera, const abi::EspEntityBoundsV1* bounds,
    abi::StringViewV1 value, std::uint32_t color) {
    if (value.data == nullptr || value.size == 0) return 0;
    const ProjectedEntityBox* projected = ProjectEntityBox(camera, bounds);
    if (projected == nullptr) return 0;
    const char* const text_end = value.data + value.size;
    const ImVec2 size = ImGui::CalcTextSize(value.data, text_end);
    const ImVec2 position(
        (projected->minimum_x + projected->maximum_x - size.x) * 0.5F,
        projected->minimum_y - size.y - 4.0F);
    ImDrawList* draw_list = ImGui::GetForegroundDrawList();
    draw_list->AddRectFilled(
        ImVec2(position.x - 3.0F, position.y - 2.0F),
        ImVec2(position.x + size.x + 3.0F, position.y + size.y + 2.0F),
        Rgba(0, 0, 0, 180), 2.0F);
    draw_list->AddText(nullptr, 0.0F, position, color, value.data, text_end);
    return 1;
}

// Overlay calls draw on the foreground list of the main viewport in viewport-local pixels.
ImVec2 OverlayPoint(const float x, const float y) noexcept {
    const ImVec2 origin = ImGui::GetMainViewport()->Pos;
    return ImVec2(origin.x + x, origin.y + y);
}

ImVec4 OverlayColor(const std::uint32_t rgba) noexcept {
    return ImVec4(static_cast<float>(rgba & 0xffU) / 255.0F,
        static_cast<float>((rgba >> 8U) & 0xffU) / 255.0F,
        static_cast<float>((rgba >> 16U) & 0xffU) / 255.0F,
        static_cast<float>((rgba >> 24U) & 0xffU) / 255.0F);
}

void ABC_CALL OverlayViewportSize(void*, float* width, float* height) {
    const ImVec2 size = ImGui::GetMainViewport()->Size;
    if (width != nullptr) *width = size.x;
    if (height != nullptr) *height = size.y;
}

constexpr std::size_t kGlassStyleMinimumSize =
    offsetof(abi::UiGlassStyleV1, scale) + sizeof(abi::UiGlassStyleV1::scale);

// Reads a plugin glass style. Returns false for a style the host cannot use.
bool OverlayGlassOptions(const abi::UiGlassStyleV1* style, glass::SurfaceOptions& options,
    float& opacity) noexcept {
    if (style == nullptr || style->struct_size < kGlassStyleMinimumSize ||
        style->variant > abi::kUI_GLASS_V1_THUMB) {
        return false;
    }
    options.variant = static_cast<glass::Variant>(style->variant);
    options.rounding = (std::max)(0.0F, style->rounding);
    options.scale = style->scale > 0.0F ? style->scale : 1.0F;
    options.shadow = (style->flags & abi::kUI_GLASS_V1_NO_SHADOW) == 0;
    options.clip = false;
    if ((style->tint_rgba >> 24U) != 0) options.tint = OverlayColor(style->tint_rgba);
    options.rim = (style->flags & abi::kUI_GLASS_V1_NO_RIM) == 0;
    options.edge_feather = 1.5F;
    if (style->struct_size >= offsetof(abi::UiGlassStyleV1, refraction_scale) +
            sizeof(style->refraction_scale) &&
        std::isfinite(style->refraction_scale) && style->refraction_scale > 0.0F) {
        options.refraction_scale = (std::min)(style->refraction_scale, 4.0F);
    }
    opacity = 1.0F;
    if (style->struct_size >= offsetof(abi::UiGlassStyleV1, opacity) + sizeof(style->opacity) &&
        std::isfinite(style->opacity)) {
        opacity = std::clamp(style->opacity, 0.0F, 1.0F);
    }
    return opacity > 0.0F;
}

// The surface refracts what the frame holds at this point, earlier overlay calls included.
// The thumb only needs the sharp copy. Opacity rides on the style alpha the material reads.
template <typename DrawFn>
int DrawOverlayGlass(const glass::SurfaceOptions& options, const float opacity, DrawFn draw) {
    ImDrawList* const list = ImGui::GetForegroundDrawList();
    glass::CaptureBackdrop(list, options.variant != glass::Variant::Thumb);
    float& alpha = ImGui::GetStyle().Alpha;
    const float saved = alpha;
    alpha *= opacity;
    draw(list);
    alpha = saved;
    return glass::Active() ? 1 : 0;
}

int ABC_CALL OverlayGlass(void*, float x, float y, float width, float height,
    const abi::UiGlassStyleV1* style) {
    glass::SurfaceOptions options;
    float opacity{};
    if (!OverlayGlassOptions(style, options, opacity)) return 0;
    return DrawOverlayGlass(options, opacity, [&](ImDrawList* list) {
        glass::DrawSurface(list, OverlayPoint(x, y), OverlayPoint(x + width, y + height), options);
    });
}

int ABC_CALL OverlayGlassRingSector(void*, float center_x, float center_y,
    float inner_radius, float outer_radius, float angle_start, float angle_end,
    const abi::UiGlassStyleV1* style) {
    glass::SurfaceOptions options;
    float opacity{};
    if (!OverlayGlassOptions(style, options, opacity) || !std::isfinite(center_x) ||
        !std::isfinite(center_y) || !std::isfinite(angle_start) || !std::isfinite(angle_end)) {
        return 0;
    }
    return DrawOverlayGlass(options, opacity, [&](ImDrawList* list) {
        glass::DrawSectorSurface(list, OverlayPoint(center_x, center_y), inner_radius,
            outer_radius, angle_start, angle_end, options);
    });
}

void ABC_CALL OverlayRectFilled(void*, float x, float y, float width, float height,
    std::uint32_t color, float rounding) {
    ImGui::GetForegroundDrawList()->AddRectFilled(
        OverlayPoint(x, y), OverlayPoint(x + width, y + height), color, rounding);
}

void ABC_CALL OverlayLine(void*, float x0, float y0, float x1, float y1,
    std::uint32_t color, float thickness) {
    ImGui::GetForegroundDrawList()->AddLine(
        OverlayPoint(x0, y0), OverlayPoint(x1, y1), color, thickness);
}

void ABC_CALL OverlayCircle(void*, float center_x, float center_y, float radius,
    std::uint32_t color, float thickness) {
    ImGui::GetForegroundDrawList()->AddCircle(
        OverlayPoint(center_x, center_y), radius, color, 0, thickness);
}

void ABC_CALL OverlayRingSector(void*, float center_x, float center_y,
    float inner_radius, float outer_radius, float angle_start, float angle_end,
    std::uint32_t color) {
    if (!(outer_radius > inner_radius) || !(inner_radius >= 0.0F) ||
        !(angle_end > angle_start)) {
        return;
    }
    ImDrawList* const list = ImGui::GetForegroundDrawList();
    const ImVec2 center = OverlayPoint(center_x, center_y);
    const int segments = (std::max)(
        4, static_cast<int>((angle_end - angle_start) * outer_radius / 6.0F));
    list->PathArcTo(center, outer_radius, angle_start, angle_end, segments);
    list->PathArcTo(center, inner_radius, angle_end, angle_start, segments);
    list->PathFillConcave(color);
}

void ABC_CALL OverlayMeasureText(
    void*, abi::StringViewV1 value, float font_size, float* width, float* height) {
    ImVec2 size{};
    if (value.data != nullptr && value.size != 0) {
        ImFont* const font = ImGui::GetFont();
        const float pixels = font_size > 0.0F ? font_size : ImGui::GetFontSize();
        size = font->CalcTextSizeA(pixels, FLT_MAX, 0.0F, value.data, value.data + value.size);
    }
    if (width != nullptr) *width = size.x;
    if (height != nullptr) *height = size.y;
}

void ABC_CALL OverlayText(void*, float x, float y, abi::StringViewV1 value,
    std::uint32_t color, float font_size) {
    if (value.data == nullptr || value.size == 0) return;
    ImGui::GetForegroundDrawList()->AddText(ImGui::GetFont(),
        font_size > 0.0F ? font_size : ImGui::GetFontSize(), OverlayPoint(x, y), color,
        value.data, value.data + value.size);
}

int DrawPrimitives(ImDrawList* draw_list, const ImVec2 origin,
    const abi::UiScreenPrimitiveV1* primitives, const std::size_t count) {
    constexpr std::size_t kMaximumPrimitives = 1U << 20U;
    if (primitives == nullptr || count == 0 || count > kMaximumPrimitives)
        return 0;
    for (std::size_t index{}; index != count; ++index) {
        const auto& primitive = primitives[index];
        if (primitive.struct_size < sizeof(primitive) ||
            !std::isfinite(primitive.x) || !std::isfinite(primitive.y) ||
            !std::isfinite(primitive.width) || !std::isfinite(primitive.height) ||
            !std::isfinite(primitive.thickness))
            return 0;
        const ImVec2 first(origin.x + primitive.x, origin.y + primitive.y);
        if (primitive.kind == abi::kUI_SCREEN_PRIMITIVE_V1_LINE) {
            draw_list->AddLine(
                first, ImVec2(origin.x + primitive.width, origin.y + primitive.height),
                primitive.color_rgba,
                primitive.thickness > 0.0F ? primitive.thickness : 1.0F);
        } else if (primitive.kind == abi::kUI_SCREEN_PRIMITIVE_V1_FILLED_RECT) {
            draw_list->AddRectFilled(
                first, ImVec2(first.x + primitive.width, first.y + primitive.height),
                primitive.color_rgba);
        } else if (primitive.kind == abi::kUI_SCREEN_PRIMITIVE_V1_OUTLINE_RECT) {
            draw_list->AddRect(
                first, ImVec2(first.x + primitive.width, first.y + primitive.height),
                primitive.color_rgba, 0.0F, 0,
                primitive.thickness > 0.0F ? primitive.thickness : 1.0F);
        } else if (primitive.kind == abi::kUI_SCREEN_PRIMITIVE_V1_FILLED_CIRCLE) {
            if (!(primitive.width > 0.0F)) return 0;
            draw_list->AddCircleFilled(first, primitive.width, primitive.color_rgba);
        } else if (primitive.kind == abi::kUI_SCREEN_PRIMITIVE_V1_OUTLINE_CIRCLE) {
            if (!(primitive.width > 0.0F)) return 0;
            draw_list->AddCircle(
                first, primitive.width, primitive.color_rgba, 0,
                primitive.thickness > 0.0F ? primitive.thickness : 1.0F);
        } else {
            return 0;
        }
    }
    return 1;
}

int ABC_CALL DrawScreenPrimitives(
    void*, const abi::UiScreenPrimitiveV1* primitives, const std::size_t count) {
    return DrawPrimitives(ImGui::GetBackgroundDrawList(), {}, primitives, count);
}

#if ABC_SDK_UI_HAS_ITEM_DRAWING
int ABC_CALL ItemHoverFraction(void*, float* fraction) {
    if (!fraction || !ImGui::IsItemHovered()) return 0;
    const float width = ImGui::GetItemRectSize().x;
    if (width <= 0.0F) return 0;
    *fraction = std::clamp((ImGui::GetMousePos().x - ImGui::GetItemRectMin().x) / width,
        0.0F, 1.0F);
    return 1;
}

int ABC_CALL DrawItemPrimitives(
    void*, const abi::UiScreenPrimitiveV1* primitives, const std::size_t count) {
    if (!ImGui::IsItemVisible()) return 0;
    auto* list = ImGui::GetWindowDrawList();
    const ImVec2 origin = ImGui::GetItemRectMin();
    list->PushClipRect(origin, ImGui::GetItemRectMax(), true);
    struct RestoreClip {
        ImDrawList* list;
        ~RestoreClip() { list->PopClipRect(); }
    } restore{list};
    return DrawPrimitives(list, origin, primitives, count);
}

int ABC_CALL ItemPointer(void*, float* x, float* y, std::int32_t* pressed) {
    if (!x || !y || !pressed || !ImGui::IsItemHovered()) return 0;
    const auto origin = ImGui::GetItemRectMin();
    const auto mouse = ImGui::GetMousePos();
    *x = mouse.x - origin.x;
    *y = mouse.y - origin.y;
    *pressed = ImGui::IsMouseClicked(ImGuiMouseButton_Left) ? 1 : 0;
    return 1;
}
#endif

#if ABC_SDK_UI_HAS_LAYOUT
int ABC_CALL GetLayoutMetrics(void*, abi::UiLayoutMetricsV1* metrics) {
    if (metrics == nullptr || metrics->struct_size < sizeof(*metrics)) return 0;
    const auto available = ImGui::GetContentRegionAvail();
    const auto& style = ImGui::GetStyle();
    *metrics = {sizeof(*metrics), 0, available.x, available.y, ImGui::GetCursorPosX(),
        ImGui::GetFontSize(), ImGui::GetFrameHeight(), style.ItemSpacing.x,
        style.ItemSpacing.y, style.FramePadding.x, style.CellPadding.x, style.CellPadding.y,
        glass::TabBarTrailingHeight()};
    return 1;
}

void ABC_CALL DrawScreenText(void*, float x, float y, abi::StringViewV1 text,
    std::uint32_t color, float font_size) {
    if (text.data == nullptr || text.size == 0) return;
    ImGui::GetBackgroundDrawList()->AddText(ImGui::GetFont(),
        font_size > 0.0F ? font_size : ImGui::GetFontSize(), OverlayPoint(x, y), color,
        text.data, text.data + text.size);
}

#endif

#if ABC_SDK_UI_HAS_COMBO
int ABC_CALL Combo(void*, abi::StringViewV1 label,
    const abi::StringViewV1* items, const std::size_t item_count,
    std::size_t* selected_index) {
    try {
        if (items == nullptr || selected_index == nullptr || item_count == 0U ||
            item_count > static_cast<std::size_t>((std::numeric_limits<int>::max)()) ||
            *selected_index >= item_count) return 0;
        const SmallCString label_text(label);
        const SmallCString preview(items[*selected_index]);
        bool changed{};
        if (ImGui::BeginCombo(label_text.c_str(), preview.c_str())) {
            struct EndCombo {
                ~EndCombo() { ImGui::EndCombo(); }
            } end_combo;
            if (ImGui::IsWindowAppearing()) {
                ImGui::SetScrollY(static_cast<float>(*selected_index) * ImGui::GetTextLineHeightWithSpacing());
            }
            ImGuiListClipper clipper;
            clipper.Begin(static_cast<int>(item_count));
            clipper.IncludeItemByIndex(static_cast<int>(*selected_index));
            while (clipper.Step()) {
                for (int i = clipper.DisplayStart; i < clipper.DisplayEnd; ++i) {
                    const auto index = static_cast<std::size_t>(i);
                    const SmallCString text(items[index]);
                    const bool selected = index == *selected_index;
                    ImGui::PushID(i);
                    if (ImGui::Selectable(text.c_str(), selected) && !selected) {
                        *selected_index = index;
                        changed = true;
                    }
                    if (selected) ImGui::SetItemDefaultFocus();
                    ImGui::PopID();
                }
            }
        }
        return changed ? 1 : 0;
    } catch (...) {
        return 0;
    }
}
#endif

const abi::UiServiceV1 kUiService{
    sizeof(abi::UiServiceV1), abi::kUI_SERVICE_V1_VERSION, nullptr,
    SetNextWindowSize, BeginWindow, EndWindow, Text, Button, DrawEntityBbox,
    Checkbox, SliderFloat, ColorEdit4, DrawEntityBox3d, DrawEntityLabel,
    Separator, BeginChild, EndChild, BeginTable, TableNextRow, TableNextColumn,
    EndTable, BeginMenu, EndMenu, OpenPopup, BeginPopupModal, EndPopup,
    CloseCurrentPopup, FilterMatch, FrameState,
    SetNextWindowSizeConstraints, GetWindowSize, InputUInt32, InputDouble,
    DeveloperModeEnabled, InputText, ButtonEnabled, SameLine, SetCursorPosX, TextLink,
    BeginTabBar, BeginTabItem, EndTabItem, EndTabBar,
    TextWrapped, BeginChildAutoFitY, SliderFloatEnabled, SetNextItemWidth,
    OverlayViewportSize, OverlayGlass, OverlayRectFilled, OverlayLine, OverlayCircle,
    OverlayRingSector, OverlayMeasureText, OverlayText, OverlayGlassRingSector,
    DrawScreenPrimitives, CheckboxSquare, ButtonSelected
#if ABC_SDK_UI_HAS_LAYOUT
    , GetLayoutMetrics, DrawScreenText
#endif
#if ABC_SDK_UI_HAS_BUTTON_OVER_LAST_ITEM
    , ButtonOverLastItem
#endif
#if ABC_SDK_UI_HAS_COMBO
    , Combo
#endif
#if ABC_SDK_UI_HAS_ITEM_DRAWING
    , ItemHoverFraction, DrawItemPrimitives, ItemPointer
#endif
};

}  // namespace

const abi::UiServiceV1* HostUiServiceTable() noexcept {
    return &kUiService;
}

void SetHostUiMenusCollapsed(bool collapsed) noexcept {
#if ABC_UI_FORCE_MANAGEMENT_VISIBLE_WHEN_SUPPRESSED
    if (collapsed && g_plugin_draw_suppressed.load()) return;
#endif
    g_menus_collapsed.store(collapsed);
    g_menu_state_pending.store(true);
}

bool HostUiMenusCollapsed() noexcept { return g_menus_collapsed.load(); }

void SetHostUiAllHidden(bool hidden) noexcept {
#if ABC_UI_FORCE_MANAGEMENT_VISIBLE_WHEN_SUPPRESSED
    if (hidden && g_plugin_draw_suppressed.load()) return;
#endif
    g_all_hidden.store(hidden);
}

bool HostUiAllHidden() noexcept { return g_all_hidden.load(); }
bool HostUiHasPresentedWindow() noexcept { return g_presented_window.load(); }

void RequestHostUiManagementExpansion() noexcept {
    g_management_expansion_requested.store(true);
    SetHostUiMenusCollapsed(false);
}

bool ConsumeHostUiManagementExpansionRequest() noexcept {
    return g_management_expansion_requested.exchange(false);
}

bool HostUiMenusCaptureMouse() noexcept {
    // While the platform menu is expanded the cursor must always be owned by
    // the overlay. The Automatic policy's WantCaptureMouse gate deadlocks here:
    // when the game hides the cursor it never lands on an ImGui window, so
    // capture stays false, NoMouse is set, ImGui ignores the mouse, and
    // WantCaptureMouse can never become true again.
    return !g_all_hidden.load() && !g_menus_collapsed.load();
}

void SetHostUiInputCapturePolicy(const PlatformInputCapturePolicy policy) noexcept {
    g_input_capture_policy.store(policy);
}

void SetHostUiDeveloperMode(const bool enabled) noexcept {
    g_developer_mode.store(enabled);
}

bool HostUiDeveloperModeEnabled() noexcept { return g_developer_mode.load(); }

void SetHostUiPluginDrawSuppressed(const bool suppressed) noexcept {
#if ABC_UI_FORCE_MANAGEMENT_VISIBLE_WHEN_SUPPRESSED
    const bool was_suppressed = g_plugin_draw_suppressed.exchange(suppressed);
    if (suppressed && !was_suppressed) {
        SetHostUiAllHidden(false);
        SetHostUiMenusCollapsed(false);
    }
#else
    g_plugin_draw_suppressed.store(suppressed);
#endif
}

bool HostUiPluginDrawSuppressed() noexcept {
#if ABC_UI_FORCE_MANAGEMENT_VISIBLE_WHEN_SUPPRESSED
    return g_plugin_draw_suppressed.load();
#else
    return g_all_hidden.load() || g_plugin_draw_suppressed.load();
#endif
}

std::optional<std::string> ConsumeHostUiExternalUrlRequest() noexcept {
    std::scoped_lock lock(g_external_url_mutex);
    std::optional<std::string> request;
    request.swap(g_pending_external_url);
    return request;
}

bool HostUiCurrentWindowLocked() noexcept {
    ImGuiWindow* const window = CurrentHostWindow();
    if (window == nullptr) return false;
    const auto found = g_window_locks.find(window->ID);
    return found != g_window_locks.end() && found->second;
}

void SetHostUiCurrentWindowLocked(const bool locked) noexcept {
    ImGuiWindow* const window = CurrentHostWindow();
    if (window == nullptr) return;
    g_window_locks[window->ID] = locked;
}

void SetHostUiNavigationBounds(const ImRect& bounds) noexcept {
    g_navigation_bounds = bounds;
}

void PrepareHostUiFrame() noexcept {
    g_navigation_bounds = {};
    g_presented_window.store(false);
    g_apply_menu_state.Set(!g_all_hidden.load() && g_menu_state_pending.exchange(false));
    g_frame_menus_collapsed.Set(g_menus_collapsed.load());
}

bool UpdateHostUiWindowState() noexcept {
    ImGuiWindow* window = ImGui::GetCurrentWindow();
    if (window == nullptr) return true;
    if (window->TitleBarHeight <= 0.0F) {
        if (window->Collapsed) ImGui::SetWindowCollapsed(window, false, ImGuiCond_Always);
        return true;
    }
    bool& locked = g_window_locks[window->ID];
    if (window->TitleBarHeight > 0.0F && DrawWindowLockButton(*window, locked)) locked = !locked;
    if (locked) {
        if (window->Collapsed) ImGui::SetWindowCollapsed(window, false, ImGuiCond_Always);
    } else if (g_frame_menus_collapsed.Get()) {
        if (!window->Collapsed) ImGui::SetWindowCollapsed(window, true, ImGuiCond_Always);
    } else if (g_apply_menu_state.Get() && window->Collapsed) {
        ImGui::SetWindowCollapsed(window, false, ImGuiCond_Always);
    }
    return !window->Collapsed;
}

ABC_NAMESPACE_END
