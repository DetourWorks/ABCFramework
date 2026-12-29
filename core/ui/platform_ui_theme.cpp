// Shared palette tokens, responsive font atlas and rounded glass control geometry.
#include <abc/brand_config.hpp>
#include <abc/platform_ui_theme.hpp>
#include <abc/prepared_font_atlas.hpp>
#include <abc/liquid_glass.hpp>

#include <imgui.h>

#include <abc/gb2312.hpp>

#include <algorithm>
#include <array>
#include <atomic>
#include <cmath>
#include <charconv>
#include <cstring>
#include <fstream>
#include <iterator>
#include <limits>
#include <map>
#include <memory>
#include <mutex>
#include <set>
#include <string>
#include <vector>

ABC_NAMESPACE_BEGIN
namespace {

constexpr PlatformUiColor Color(
    const float red, const float green, const float blue, const float alpha = 1.0f) {
    return {red, green, blue, alpha};
}

/* Field order matches PlatformUiThemeColors exactly. */
constexpr PlatformUiThemeColors kMoss{
    Color(0.949f, 0.957f, 0.965f), Color(0.451f, 0.490f, 0.533f),
    Color(0.078f, 0.090f, 0.102f), Color(0.106f, 0.125f, 0.145f),
    Color(0.137f, 0.165f, 0.192f), Color(0.204f, 0.235f, 0.271f),
    Color(0.106f, 0.125f, 0.145f), Color(0.137f, 0.165f, 0.192f),
    Color(0.150f, 0.180f, 0.208f), Color(0.106f, 0.125f, 0.145f),
    Color(0.137f, 0.165f, 0.192f), Color(0.180f, 0.260f, 0.255f),
    Color(0.345f, 0.718f, 0.647f), Color(0.415f, 0.773f, 0.706f),
    Color(0.290f, 0.635f, 0.570f), Color(0.345f, 0.718f, 0.647f, 0.16f),
    Color(0.380f, 0.788f, 0.545f), Color(0.882f, 0.675f, 0.322f),
    Color(0.898f, 0.435f, 0.447f), Color(0.431f, 0.659f, 0.996f),
    Color(0.063f, 0.129f, 0.122f), Color(0.063f, 0.075f, 0.090f),
    Color(0.086f, 0.102f, 0.118f), Color(0.090f, 0.106f, 0.122f),
    Color(0.118f, 0.141f, 0.165f), Color(0.125f, 0.149f, 0.173f),
    Color(0.094f, 0.114f, 0.133f), Color(0.298f, 0.337f, 0.380f),
    Color(0.851f, 0.973f, 0.945f), Color(0.125f, 0.149f, 0.173f),
    Color(0.306f, 0.349f, 0.396f), Color(0.118f, 0.141f, 0.165f, 0.98f),
};

constexpr PlatformUiThemeColors kAurora{
    Color(0.925f, 0.957f, 1.000f), Color(0.560f, 0.650f, 0.760f),
    Color(0.055f, 0.078f, 0.130f), Color(0.075f, 0.106f, 0.170f),
    Color(0.110f, 0.150f, 0.230f), Color(0.200f, 0.290f, 0.420f),
    Color(0.075f, 0.106f, 0.170f), Color(0.110f, 0.150f, 0.230f),
    Color(0.130f, 0.200f, 0.300f), Color(0.075f, 0.106f, 0.170f),
    Color(0.110f, 0.150f, 0.230f), Color(0.100f, 0.300f, 0.400f),
    Color(0.380f, 0.780f, 0.960f), Color(0.550f, 0.860f, 1.000f),
    Color(0.250f, 0.640f, 0.900f), Color(0.380f, 0.780f, 0.960f, 0.16f),
    Color(0.350f, 0.880f, 0.780f), Color(0.980f, 0.750f, 0.250f),
    Color(0.980f, 0.420f, 0.520f), Color(0.550f, 0.700f, 1.000f),
    Color(0.030f, 0.100f, 0.160f), Color(0.035f, 0.055f, 0.100f),
    Color(0.060f, 0.090f, 0.150f), Color(0.080f, 0.120f, 0.190f),
    Color(0.100f, 0.140f, 0.220f), Color(0.120f, 0.180f, 0.270f),
    Color(0.080f, 0.120f, 0.180f), Color(0.290f, 0.400f, 0.530f),
    Color(0.900f, 0.980f, 1.000f), Color(0.100f, 0.140f, 0.220f),
    Color(0.300f, 0.420f, 0.580f), Color(0.070f, 0.110f, 0.170f, 0.98f),
};

constexpr PlatformUiThemeColors kEmber{
    Color(1.000f, 0.950f, 0.910f), Color(0.710f, 0.630f, 0.580f),
    Color(0.090f, 0.065f, 0.050f), Color(0.140f, 0.090f, 0.070f),
    Color(0.210f, 0.130f, 0.100f), Color(0.320f, 0.220f, 0.170f),
    Color(0.140f, 0.090f, 0.070f), Color(0.210f, 0.130f, 0.100f),
    Color(0.250f, 0.150f, 0.110f), Color(0.140f, 0.090f, 0.070f),
    Color(0.210f, 0.130f, 0.100f), Color(0.360f, 0.190f, 0.130f),
    Color(0.940f, 0.480f, 0.320f), Color(1.000f, 0.620f, 0.450f),
    Color(0.780f, 0.300f, 0.200f), Color(0.940f, 0.480f, 0.320f, 0.16f),
    Color(0.400f, 0.820f, 0.630f), Color(0.960f, 0.730f, 0.350f),
    Color(1.000f, 0.400f, 0.380f), Color(0.550f, 0.700f, 0.930f),
    Color(0.170f, 0.060f, 0.030f), Color(0.065f, 0.045f, 0.035f),
    Color(0.120f, 0.075f, 0.060f), Color(0.160f, 0.100f, 0.080f),
    Color(0.190f, 0.120f, 0.095f), Color(0.230f, 0.140f, 0.105f),
    Color(0.150f, 0.090f, 0.070f), Color(0.430f, 0.300f, 0.240f),
    Color(0.990f, 0.910f, 0.860f), Color(0.170f, 0.110f, 0.085f),
    Color(0.450f, 0.300f, 0.230f), Color(0.150f, 0.095f, 0.075f, 0.98f),
};

constexpr PlatformUiThemeColors kPaper{
    Color(0.110f, 0.160f, 0.230f), Color(0.350f, 0.420f, 0.510f),
    Color(0.940f, 0.960f, 0.980f), Color(1.000f, 1.000f, 1.000f),
    Color(1.000f, 1.000f, 1.000f), Color(0.760f, 0.810f, 0.880f),
    Color(0.970f, 0.980f, 1.000f), Color(0.900f, 0.940f, 0.990f),
    Color(0.840f, 0.900f, 0.980f), Color(0.910f, 0.940f, 0.980f),
    Color(0.850f, 0.900f, 0.970f), Color(0.790f, 0.860f, 0.950f),
    Color(0.140f, 0.390f, 0.860f), Color(0.220f, 0.490f, 0.950f),
    Color(0.100f, 0.310f, 0.730f), Color(0.140f, 0.390f, 0.860f, 0.14f),
    Color(0.120f, 0.620f, 0.420f), Color(0.780f, 0.480f, 0.050f),
    Color(0.780f, 0.190f, 0.230f), Color(0.160f, 0.400f, 0.760f),
    Color(1.000f, 1.000f, 1.000f), Color(0.880f, 0.920f, 0.970f),
    Color(0.900f, 0.940f, 0.980f), Color(0.940f, 0.960f, 0.990f),
    Color(0.980f, 0.990f, 1.000f), Color(0.910f, 0.950f, 1.000f),
    Color(0.820f, 0.870f, 0.930f), Color(0.610f, 0.680f, 0.780f),
    Color(1.000f, 1.000f, 1.000f), Color(0.900f, 0.930f, 0.980f),
    Color(0.600f, 0.680f, 0.800f), Color(0.960f, 0.970f, 1.000f, 0.98f),
};

// Neutral dark palette shared by host surfaces.
constexpr PlatformUiThemeColors kHub{
    Color(0.950f, 0.950f, 0.950f), Color(0.700f, 0.700f, 0.700f),
    Color(0.106f, 0.106f, 0.106f), Color(0.161f, 0.161f, 0.161f),
    Color(0.161f, 0.161f, 0.161f), Color(0.350f, 0.350f, 0.350f),
    Color(0.161f, 0.161f, 0.161f), Color(0.161f, 0.161f, 0.161f),
    Color(0.161f, 0.161f, 0.161f), Color(0.161f, 0.161f, 0.161f),
    Color(0.161f, 0.161f, 0.161f), Color(0.161f, 0.161f, 0.161f),
    Color(1.000f, 0.639f, 0.102f), Color(1.000f, 0.725f, 0.302f),
    Color(0.820f, 0.420f, 0.020f), Color(1.000f, 0.639f, 0.102f, 0.16f),
    Color(0.360f, 0.820f, 0.560f), Color(1.000f, 0.639f, 0.102f),
    Color(0.940f, 0.320f, 0.300f), Color(0.420f, 0.660f, 0.960f),
    Color(0.106f, 0.106f, 0.106f), Color(0.106f, 0.106f, 0.106f),
    Color(0.161f, 0.161f, 0.161f), Color(0.161f, 0.161f, 0.161f),
    Color(0.161f, 0.161f, 0.161f), Color(0.161f, 0.161f, 0.161f),
    Color(0.106f, 0.106f, 0.106f), Color(0.350f, 0.350f, 0.350f),
    Color(1.000f, 0.930f, 0.800f), Color(0.161f, 0.161f, 0.161f),
    Color(0.350f, 0.350f, 0.350f), Color(0.161f, 0.161f, 0.161f, 0.98f),
};

// Naiwa palette: cream #ffeeba, yellow #fcce44 and dark cocoa text.
constexpr PlatformUiThemeColors kNaiwa{
    Color(0.290f, 0.227f, 0.071f), Color(0.541f, 0.455f, 0.251f),
    Color(1.000f, 0.933f, 0.729f), Color(1.000f, 0.965f, 0.847f),
    Color(1.000f, 0.973f, 0.886f), Color(0.863f, 0.725f, 0.392f),
    Color(1.000f, 0.965f, 0.847f), Color(1.000f, 0.925f, 0.690f),
    Color(1.000f, 0.901f, 0.593f), Color(1.000f, 0.937f, 0.769f),
    Color(1.000f, 0.890f, 0.564f), Color(1.000f, 0.855f, 0.418f),
    Color(0.988f, 0.808f, 0.267f), Color(1.000f, 0.867f, 0.431f),
    Color(0.910f, 0.706f, 0.141f), Color(0.988f, 0.808f, 0.267f, 0.16f),
    Color(0.298f, 0.686f, 0.416f), Color(0.910f, 0.569f, 0.165f),
    Color(0.851f, 0.325f, 0.310f), Color(0.290f, 0.565f, 0.851f),
    Color(0.227f, 0.173f, 0.031f), Color(1.000f, 0.890f, 0.627f),
    Color(1.000f, 0.910f, 0.682f), Color(1.000f, 0.945f, 0.788f),
    Color(1.000f, 0.965f, 0.847f), Color(0.929f, 0.891f, 0.769f),
    Color(0.941f, 0.863f, 0.682f), Color(0.863f, 0.725f, 0.392f),
    Color(0.290f, 0.227f, 0.071f), Color(1.000f, 0.965f, 0.847f),
    Color(0.863f, 0.725f, 0.392f), Color(1.000f, 0.973f, 0.886f, 0.98f),
};

constexpr PlatformUiColor MixColor(
    const PlatformUiColor& from, const PlatformUiColor& to, const float amount) noexcept {
    return Color(
        from.red + (to.red - from.red) * amount,
        from.green + (to.green - from.green) * amount,
        from.blue + (to.blue - from.blue) * amount,
        from.alpha + (to.alpha - from.alpha) * amount);
}

/* Derive a full theme from the five user-supplied tokens.  Deriving rather than asking
 * for 32 colours means a custom palette cannot be half-specified: every slot that is not
 * an override is computed to be consistent with the ones that are. */
PlatformUiThemeColors BuildCustomTheme(const PlatformUiCustomColors& colors) noexcept {
    PlatformUiThemeColors theme = kHub;
    theme.text = colors.text;
    theme.text_muted = MixColor(colors.child_background, colors.text, 0.62f);
    theme.window_background = colors.window_background;
    theme.child_background = colors.child_background;
    theme.popup_background = colors.child_background;
    theme.border = colors.border;
    theme.frame = colors.child_background;
    theme.frame_hovered = MixColor(colors.child_background, colors.accent, 0.12f);
    theme.frame_active = MixColor(colors.child_background, colors.accent, 0.22f);
    theme.button = colors.child_background;
    theme.button_hovered = MixColor(colors.child_background, colors.accent, 0.12f);
    theme.button_active = MixColor(colors.child_background, colors.accent, 0.22f);
    theme.accent = colors.accent;
    theme.accent_hovered = MixColor(colors.accent, Color(1.0f, 1.0f, 1.0f), 0.18f);
    theme.accent_active = MixColor(colors.accent, Color(0.0f, 0.0f, 0.0f), 0.18f);
    theme.accent_soft = Color(colors.accent.red, colors.accent.green, colors.accent.blue, 0.16f);
    // Pick the inverse text colour from the accent's luminance so a light accent does not
    // get white-on-white labels.  Rec. 709 weights preserve contrast for light accents.
    const float accent_luminance = 0.2126f * colors.accent.red +
        0.7152f * colors.accent.green + 0.0722f * colors.accent.blue;
    theme.inverse_text = accent_luminance >= 0.58f
        ? Color(0.06f, 0.06f, 0.06f) : Color(0.96f, 0.96f, 0.96f);
    theme.navigation_background = colors.window_background;
    theme.header_background = colors.child_background;
    theme.toolbar_background = colors.child_background;
    theme.panel_background = colors.child_background;
    theme.row_hovered = MixColor(colors.child_background, colors.text, 0.08f);
    theme.toggle_off = colors.window_background;
    theme.toggle_off_border = colors.border;
    theme.toggle_on_knob = colors.text;
    theme.icon_fill = colors.child_background;
    theme.icon_border = colors.border;
    theme.toast_background = Color(colors.child_background.red,
        colors.child_background.green, colors.child_background.blue, 0.98f);
    return theme;
}

PlatformUiCustomColors g_custom_colors;
PlatformUiThemeColors g_custom_theme = BuildCustomTheme(g_custom_colors);
std::atomic<PlatformUiPalette> g_palette{PlatformUiPalette::Naiwa};
std::atomic<float> g_surface_alpha{1.0f};
PlatformUiThemeColors g_surface_theme = ABC_UI_THEME_INITIAL_NAIWA ? kNaiwa : kHub;
std::filesystem::path g_runtime_root;

const PlatformUiThemeColors& BaseTheme() noexcept {
    switch (g_palette.load(std::memory_order_relaxed)) {
        case PlatformUiPalette::Aurora: return kAurora;
        case PlatformUiPalette::Ember: return kEmber;
        case PlatformUiPalette::Paper: return kPaper;
        case PlatformUiPalette::Custom: return g_custom_theme;
        case PlatformUiPalette::Moss: return kMoss;
        case PlatformUiPalette::Hub: return kHub;
        case PlatformUiPalette::Naiwa: return kNaiwa;
    }
    return kNaiwa;
}

void RefreshSurfaceTheme() noexcept {
    g_surface_theme = BaseTheme();
    const float alpha = g_surface_alpha.load(std::memory_order_relaxed);
    for (PlatformUiColor* color : {&g_surface_theme.window_background,
             &g_surface_theme.child_background, &g_surface_theme.navigation_background,
             &g_surface_theme.header_background, &g_surface_theme.toolbar_background,
             &g_surface_theme.panel_background}) {
        color->alpha = ABC_UI_EMPTY_SHELL_SURFACE_FILLS ? 0.0f : color->alpha * alpha;
    }
}

// Font inputs are prepared outside Render; these process-owned caches use no TLS.
std::mutex g_font_cache_mutex;
using FontBytes = std::shared_ptr<const std::vector<unsigned char>>;
std::map<std::filesystem::path, FontBytes> g_font_cache;

ImVector<ImWchar> g_chinese_host_ranges;
ImVector<ImWchar> g_chinese_own_ranges;
std::set<std::vector<ImWchar>> g_icon_glyph_ranges;
constexpr ImWchar kGeneralPunctuation[] = {0x2000, 0x206F, 0};

constexpr float kFontSizePixels = 13.0f;
constexpr std::array kFontBakeScales{1.00f, 1.25f, 1.50f, 1.75f, 2.00f};
static_assert(sizeof(ABC_UI_FONT_NAME_PREFIX) + 15 <= sizeof(ImFontConfig::Name));
const std::string kFontNamePrefix{ABC_TEXT(ABC_UI_FONT_NAME_PREFIX)};
using FontName = std::array<char, sizeof(ImFontConfig::Name)>;
FontName BakeName(float scale) noexcept {
    FontName name{};
    std::memcpy(name.data(), kFontNamePrefix.data(), kFontNamePrefix.size());
    std::to_chars(name.data() + kFontNamePrefix.size(), name.data() + name.size() - 1, scale);
    return name;
}
const auto kHostFontNames = [] {
    std::array<FontName, kFontBakeScales.size()> names{};
    for (std::size_t i = 0; i < names.size(); ++i) names[i] = BakeName(kFontBakeScales[i]);
    return names;
}();

FontBytes CachedFontBytes(
    const std::filesystem::path& path, const bool allow_read = false) noexcept {
    try {
        {
            std::scoped_lock lock(g_font_cache_mutex);
            if (const auto found = g_font_cache.find(path); found != g_font_cache.end()) {
                return found->second;
            }
        }
        if (!allow_read) return nullptr;
        // Worker loads outside the cache lock. Render only ever looks up
        // immutable, prepared sources and cannot wait for disk access.
        std::ifstream input(path, std::ios::binary | std::ios::ate);
        const std::streamoff size = input.tellg();
        if (size <= 0 || size > (std::numeric_limits<int>::max)()) return nullptr;
        // A CJK source is several MiB. Read it in one operation and only cache
        // a complete read, so an interrupted installation can be retried.
        auto bytes = std::make_shared<std::vector<unsigned char>>(static_cast<std::size_t>(size));
        if (!input.seekg(0) || !input.read(reinterpret_cast<char*>(bytes->data()), size)) {
            return nullptr;
        }
        std::scoped_lock lock(g_font_cache_mutex);
        const auto [entry, inserted] = g_font_cache.try_emplace(path, std::move(bytes));
        return entry->second;
    } catch (...) {
        return nullptr;
    }
}

// ImGui 1.91 copies non-owned inputs on registration. An embedded atlas
// pins the cached file directly. A caller-owned atlas needs one local copy.
struct AtlasFontSource {
    FontBytes bytes;
    void* registered{};

    void Pin(FontBytes& input) noexcept {
        input = bytes;
        if (input) registered = const_cast<unsigned char*>(input->data());
    }

    ImFont* Add(ImFontAtlas& atlas, float pixels, ImFontConfig config,
        const ImWchar* ranges) noexcept {
        if (!bytes) return nullptr;
        try {
            const bool shared = registered != nullptr;
            config.FontDataOwnedByAtlas = shared;
            auto* font = atlas.AddFontFromMemoryTTF(
                shared ? registered : const_cast<unsigned char*>(bytes->data()),
                static_cast<int>(bytes->size()), pixels, &config, ranges);
            if (font) {
                auto& source = atlas.Sources.back();
                if (shared) source.FontDataOwnedByAtlas = false;
                else registered = source.FontData;
            }
            return font;
        } catch (...) {
            return nullptr;
        }
    }
};

struct FontSelection {
    ImFont* font{};
    float scale{};
};

FontSelection SelectPlatformFont(const ImFontAtlas& atlas, float requested) noexcept {
    // A launcher and a host may use different ladders. Use only this atlas's
    // sources, including when a plugin has appended its own unrelated faces.
    FontSelection largest, best;
    for (int index = 0; index < atlas.Fonts.Size; ++index) {
        ImFont* const font = atlas.Fonts[index];
        if (!font || !font->Sources) continue;
        const auto& name = font->Sources->Name;
        const auto i = static_cast<std::size_t>(index);
        float scale{};
        // The common five-size ladder needs no floating-point conversions
        // while drawing. Custom ladders may be unsorted or fractional.
        if (i < kHostFontNames.size() && std::memcmp(name, kHostFontNames[i].data(), sizeof(name)) == 0) {
            scale = kFontBakeScales[i];
        } else {
            if (std::memcmp(name, kFontNamePrefix.data(), kFontNamePrefix.size()) != 0) continue;
            const auto parsed = std::from_chars(name + kFontNamePrefix.size(), std::end(name), scale);
            if (parsed.ec != std::errc{} || parsed.ptr == std::end(name) || *parsed.ptr != '\0') continue;
        }
        if (scale > largest.scale) largest = {font, scale};
        if (scale >= requested && (!best.font || scale < best.scale)) best = {font, scale};
    }
    return best.font ? best : largest;
}

const ImWchar* ChineseGlyphRanges(ImFontAtlas& atlas, const bool symbol_blocks) noexcept {
    static constexpr ImWchar symbols[]{
        0x2000, 0x206F, 0x2190, 0x21FF, 0x2460, 0x24FF,
        0x2500, 0x257F, 0x25A0, 0x25FF, 0x2600, 0x26FF, 0x2700, 0x27BF, 0};
    static constexpr ImWchar additional_ideographs[]{0x5F02, 0x73AF, 0x7570, 0x74B0};
    // Atlas sources retain these range pointers until their next rebuild.
    std::scoped_lock lock(g_font_cache_mutex);
    auto& ranges = symbol_blocks ? g_chinese_host_ranges : g_chinese_own_ranges;
    if (ranges.empty()) {
        ImFontGlyphRangesBuilder builder;
        builder.AddRanges(ABC_UI_FONT_FULL_CHINESE ? atlas.GetGlyphRangesChineseFull()
            : atlas.GetGlyphRangesChineseSimplifiedCommon());
        builder.AddRanges(symbol_blocks ? symbols : kGeneralPunctuation);
        ImWchar codepoint = 0x4E00;
        for (const ImWchar offset : kGb2312IdeographOffsets) {
            codepoint = static_cast<ImWchar>(codepoint + offset);
            builder.AddChar(codepoint);
        }
        for (const ImWchar ideograph : additional_ideographs) builder.AddChar(ideograph);
        builder.BuildRanges(&ranges);
    }
    return ranges.Data;
}

const ImWchar* IconGlyphRanges(const std::span<const char32_t> icons) {
    static constexpr ImWchar full_range[]{0xE700, 0xF8FF, 0};
    if (icons.empty()) return full_range;
    std::vector<ImWchar> glyphs;
    glyphs.reserve(icons.size());
    for (const char32_t glyph : icons)
        if (glyph > 0 && glyph <= 0xFFFF) glyphs.push_back(static_cast<ImWchar>(glyph));
    std::sort(glyphs.begin(), glyphs.end());
    glyphs.erase(std::unique(glyphs.begin(), glyphs.end()), glyphs.end());
    // Sources keep these pointers even after a different atlas is baked.
    std::vector<ImWchar> ranges;
    ranges.reserve(glyphs.size() * 2 + 1);
    for (const ImWchar glyph : glyphs) {
        ranges.push_back(glyph);
        ranges.push_back(glyph);
    }
    ranges.push_back(0);
    std::scoped_lock lock(g_font_cache_mutex);
    return g_icon_glyph_ranges.insert(std::move(ranges)).first->data();
}

}  // namespace

void SetPlatformUiPalette(const PlatformUiPalette palette) noexcept {
    g_palette.store(palette, std::memory_order_relaxed);
    RefreshSurfaceTheme();
}

PlatformUiPalette GetPlatformUiPalette() noexcept {
    return g_palette.load(std::memory_order_relaxed);
}

void SetPlatformUiCustomColors(const PlatformUiCustomColors& colors) noexcept {
    g_custom_colors = colors;
    g_custom_theme = BuildCustomTheme(colors);
    RefreshSurfaceTheme();
}

const PlatformUiCustomColors& GetPlatformUiCustomColors() noexcept {
    return g_custom_colors;
}

const PlatformUiThemeColors& PlatformUiTheme() noexcept {
    return g_surface_theme;
}

void SetPlatformUiSurfaceAlpha(const float alpha) noexcept {
    g_surface_alpha.store(std::isfinite(alpha)
        ? std::clamp(alpha, kPlatformUiSurfaceAlphaMinimum, 1.0f) : 1.0f,
        std::memory_order_relaxed);
    RefreshSurfaceTheme();
}

float GetPlatformUiSurfaceAlpha() noexcept {
    return g_surface_alpha.load(std::memory_order_relaxed);
}

PlatformUiColor PlatformUiSurfaceColor() noexcept {
    auto color = BaseTheme().window_background;
#if ABC_UI_OPAQUE_WINDOW_SURFACE
    color.alpha = 1.0f;
#endif
    return color;
}

void SetPlatformUiRuntimeRoot(std::filesystem::path root) noexcept {
    g_runtime_root = std::move(root);
}

const std::filesystem::path& PlatformUiRuntimeRoot() noexcept {
    return g_runtime_root;
}

namespace {

ImVec4 ImGuiColor(const PlatformUiColor& color) noexcept {
    return {color.red, color.green, color.blue, color.alpha};
}

}  // namespace

void ApplyPlatformUiStyle() noexcept {
    ImGuiStyle& style = ImGui::GetStyle();
    style = ImGuiStyle{};
    const float scale = std::isfinite(ImGui::GetIO().FontGlobalScale) &&
            ImGui::GetIO().FontGlobalScale > 0.0f
        ? ImGui::GetIO().FontGlobalScale
        : 1.0f;
    const PlatformUiThemeColors& theme = PlatformUiTheme();
    // Liquid glass geometry: continuous, generous corners. Panels draw their
    // own material, so ImGui's child and frame borders are off and every frame
    // is a soft neutral fill derived from the text colour instead. That keeps a
    // field legible on any palette and on any glass tint without a hard outline.
    const bool glass = glass::Active();
    style.WindowRounding = 18.0f;
    style.ChildRounding = 14.0f;
    style.FrameRounding = 9.0f;
    style.PopupRounding = 14.0f;
    style.ScrollbarRounding = 9.0f;
    style.GrabRounding = 9.0f;
    style.TabRounding = 9.0f;
    style.WindowBorderSize = glass ? 0.0f : 1.0f;
    style.PopupBorderSize = glass ? 0.0f : 1.0f;
    style.ChildBorderSize = 0.0f;
    style.FrameBorderSize = 0.0f;
    style.TabBorderSize = 0.0f;
    style.TabBarBorderSize = 1.0f;
    style.TabBarOverlineSize = 0.0f;
    style.SeparatorTextBorderSize = 1.0f;
    style.WindowPadding = ImVec2(14.0f, 14.0f);
    style.FramePadding = ImVec2(10.0f, 6.0f);
    style.ItemSpacing = ImVec2(8.0f, 7.0f);
    style.ItemInnerSpacing = ImVec2(8.0f, 5.0f);
    style.CellPadding = ImVec2(8.0f, 5.0f);
    style.IndentSpacing = 16.0f;
    style.ScrollbarSize = 10.0f;
    style.GrabMinSize = 12.0f;
    style.SelectableTextAlign = ImVec2(0.0f, 0.5f);
    const auto ink = [&theme](const float alpha) {
        return ImVec4(theme.text.red, theme.text.green, theme.text.blue, alpha);
    };
    const auto accent = [&theme](const float alpha) {
        return ImVec4(theme.accent.red, theme.accent.green, theme.accent.blue, alpha);
    };
    auto* colors = style.Colors;
    colors[ImGuiCol_Text] = ImGuiColor(theme.text);
    colors[ImGuiCol_TextDisabled] = ImGuiColor(theme.text_muted);
    colors[ImGuiCol_WindowBg] = ImGuiColor(theme.window_background);
    // The owning window paints its surface; layout children stay transparent.
    colors[ImGuiCol_ChildBg] = ABC_UI_EMPTY_SHELL_SURFACE_FILLS
        ? ImGuiColor(theme.child_background) : ImVec4(0.0f, 0.0f, 0.0f, 0.0f);
    // Popups, menus and tooltips receive a glass body from the renderer, so
    // their own fill must stay out of its way.
    colors[ImGuiCol_PopupBg] = glass
        ? ImVec4(theme.popup_background.red, theme.popup_background.green,
              theme.popup_background.blue, 0.0f)
        : ImGuiColor(theme.popup_background);
    colors[ImGuiCol_Border] = ink(0.12f);
    colors[ImGuiCol_BorderShadow] = ImVec4(0.0f, 0.0f, 0.0f, 0.0f);
    colors[ImGuiCol_FrameBg] = ink(0.075f);
    colors[ImGuiCol_FrameBgHovered] = ink(0.075f);
    colors[ImGuiCol_FrameBgActive] = ink(0.15f);
    colors[ImGuiCol_TitleBg] = ImGuiColor(theme.navigation_background);
    colors[ImGuiCol_TitleBgActive] = ImGuiColor(theme.window_background);
    colors[ImGuiCol_TitleBgCollapsed] = ImGuiColor(theme.navigation_background);
    colors[ImGuiCol_MenuBarBg] = ImVec4(0.0f, 0.0f, 0.0f, 0.0f);
    colors[ImGuiCol_Button] = ink(0.085f);
    colors[ImGuiCol_ButtonHovered] = ink(0.085f);
    colors[ImGuiCol_ButtonActive] = ink(0.18f);
    colors[ImGuiCol_Header] = accent(0.20f);
    // Hover never changes a background: on glass any fill under the pointer
    // reads as a shadow. Controls signal hover through their label instead.
    colors[ImGuiCol_HeaderHovered] = ImVec4(0.0f, 0.0f, 0.0f, 0.0f);
    colors[ImGuiCol_HeaderActive] = accent(0.30f);
    colors[ImGuiCol_CheckMark] = ImGuiColor(theme.accent);
    colors[ImGuiCol_SliderGrab] = ImGuiColor(theme.accent);
    colors[ImGuiCol_SliderGrabActive] = ImGuiColor(theme.accent_active);
    colors[ImGuiCol_Separator] = ink(0.10f);
    colors[ImGuiCol_SeparatorHovered] = accent(0.55f);
    colors[ImGuiCol_SeparatorActive] = accent(0.85f);
    colors[ImGuiCol_ScrollbarBg] = ImVec4(0.0f, 0.0f, 0.0f, 0.0f);
    colors[ImGuiCol_ScrollbarGrab] = ink(0.20f);
    colors[ImGuiCol_ScrollbarGrabHovered] = ink(0.30f);
    colors[ImGuiCol_ScrollbarGrabActive] = ink(0.40f);
    colors[ImGuiCol_ResizeGrip] = accent(0.0f);
    colors[ImGuiCol_ResizeGripHovered] = accent(0.45f);
    colors[ImGuiCol_ResizeGripActive] = accent(0.80f);
    colors[ImGuiCol_Tab] = ImVec4(0.0f, 0.0f, 0.0f, 0.0f);
    colors[ImGuiCol_TabHovered] = ImVec4(0.0f, 0.0f, 0.0f, 0.0f);
    colors[ImGuiCol_TabSelected] = ink(0.11f);
    colors[ImGuiCol_TabSelectedOverline] = ImGuiColor(theme.accent);
    colors[ImGuiCol_TabDimmed] = ImVec4(0.0f, 0.0f, 0.0f, 0.0f);
    colors[ImGuiCol_TabDimmedSelected] = ink(0.08f);
    colors[ImGuiCol_TableHeaderBg] = ink(0.05f);
    colors[ImGuiCol_TableBorderStrong] = ink(0.12f);
    colors[ImGuiCol_TableBorderLight] = ink(0.07f);
    colors[ImGuiCol_TableRowBg] = ImVec4(0.0f, 0.0f, 0.0f, 0.0f);
    colors[ImGuiCol_TableRowBgAlt] = ink(0.03f);
    colors[ImGuiCol_TextLink] = ImGuiColor(theme.info);
    colors[ImGuiCol_TextSelectedBg] = accent(0.32f);
    colors[ImGuiCol_NavCursor] = ImGuiColor(theme.accent);
    colors[ImGuiCol_ModalWindowDimBg] = ImVec4(0.0f, 0.0f, 0.0f, 0.22f);
    colors[ImGuiCol_PlotLines] = ImGuiColor(theme.accent);
    colors[ImGuiCol_PlotHistogram] = ImGuiColor(theme.accent);
    style.ScaleAllSizes(scale);
}

bool ConfigurePlatformUiFontAtlas(
    const std::filesystem::path& runtime_root) noexcept {
    return ConfigurePlatformUiFontAtlas(runtime_root, PlatformUiFontBake{});
}

bool PreparePlatformUiFontSources(const std::filesystem::path& runtime_root) noexcept {
    try {
        const auto& root = runtime_root.empty() ? g_runtime_root : runtime_root;
        const bool latin = CachedFontBytes(L"C:\\Windows\\Fonts\\segoeui.ttf", true) != nullptr;
        const bool icons = CachedFontBytes(L"C:\\Windows\\Fonts\\segmdl2.ttf", true) != nullptr;
        const bool cjk = !root.empty() && CachedFontBytes(
            root / L"assets" / L"fonts" / L"NotoSansCJKsc-Regular.ttf", true) != nullptr;
        return latin && icons && cjk;
    } catch (...) {
        return false;
    }
}

bool ConfigurePlatformUiFontAtlas(
    const std::filesystem::path& runtime_root, const PlatformUiFontBake& bake) noexcept {
    static_cast<void>(PreparePlatformUiFontSources(runtime_root));
    return ConfigurePlatformUiFontAtlasFromMemory(runtime_root, bake);
}

bool ConfigurePlatformUiFontAtlasFromMemory(
    const std::filesystem::path& runtime_root, const PlatformUiFontBake& bake) noexcept {
    ImGuiIO& io = ImGui::GetIO();
    if (io.Fonts == nullptr) {
        return false;
    }
    io.FontDefault = nullptr;
    const bool complete = PopulatePlatformUiFontAtlas(*io.Fonts, runtime_root, bake);
    if (!io.Fonts->Fonts.empty()) io.FontDefault = io.Fonts->Fonts.front();
    const bool scaled = ApplyPlatformUiFontScale(1.0f);
    return complete && scaled;
}

namespace {
bool PopulateAtlas(ImFontAtlas& atlas, const std::filesystem::path& runtime_root,
    const PlatformUiFontBake& bake, PreparedFontInputs* inputs) noexcept {
    atlas.Clear();
    if (bake.tight_atlas) atlas.Flags |= ImFontAtlasFlags_NoPowerOfTwoHeight;
    else atlas.Flags &= ~ImFontAtlasFlags_NoPowerOfTwoHeight;
    const auto scales = bake.scales.empty() ? std::span<const float>(kFontBakeScales) : bake.scales;
    const auto& root = runtime_root.empty() ? g_runtime_root : runtime_root;
    AtlasFontSource latin{CachedFontBytes(L"C:\\Windows\\Fonts\\segoeui.ttf")};
    AtlasFontSource icons{CachedFontBytes(L"C:\\Windows\\Fonts\\segmdl2.ttf")};
    AtlasFontSource cjk{root.empty() ? nullptr :
        CachedFontBytes(root / L"assets" / L"fonts" / L"NotoSansCJKsc-Regular.ttf")};
    if (inputs) {
        latin.Pin((*inputs)[0]);
        cjk.Pin((*inputs)[1]);
        icons.Pin((*inputs)[2]);
    }
    const ImWchar* const icon_range = IconGlyphRanges(bake.icons);
    const ImWchar* const chinese_range = ChineseGlyphRanges(atlas, bake.symbol_blocks);
    bool complete = true;
    for (const float scale : scales) {
        ImFontConfig configuration;
        configuration.OversampleH = 2;
        configuration.OversampleV = 1;
        const auto name = BakeName(scale);
        std::memcpy(configuration.Name, name.data(), name.size());
        ImFont* const font = latin.Add(atlas, kFontSizePixels * scale, configuration, nullptr);
        if (font == nullptr) {
            complete = false;
            continue;
        }

        ImFontConfig cjk_configuration;
        cjk_configuration.MergeMode = true;
        cjk_configuration.PixelSnapH = true;
        if (!cjk.Add(atlas, kFontSizePixels * scale, cjk_configuration, chinese_range)) {
            complete = false;
        }

        ImFontConfig icon_configuration;
        icon_configuration.MergeMode = true;
        icon_configuration.PixelSnapH = true;
        icon_configuration.GlyphOffset = ImVec2(0.0f, 2.0f * scale);
        icon_configuration.GlyphMinAdvanceX = kFontSizePixels * scale;
        if (!icons.Add(atlas, 14.0f * scale, icon_configuration, icon_range)) {
            complete = false;
        }
    }
    if (atlas.Fonts.empty()) {
        atlas.AddFontDefault();
        complete = false;
    }
    return complete;
}

}  // namespace

bool PopulatePlatformUiFontAtlas(ImFontAtlas& atlas,
    const std::filesystem::path& runtime_root, const PlatformUiFontBake& bake) noexcept {
    return PopulateAtlas(atlas, runtime_root, bake, nullptr);
}

bool PopulatePreparedPlatformUiFontAtlas(ImFontAtlas& atlas,
    const std::filesystem::path& runtime_root, PreparedFontInputs& inputs) noexcept {
    return PopulateAtlas(atlas, runtime_root, {}, &inputs);
}

bool ApplyPlatformUiFontScale(const float scale) noexcept {
    if (!std::isfinite(scale) || scale <= 0.0f) {
        return false;
    }
    ImGuiIO& io = ImGui::GetIO();
    if (io.Fonts == nullptr) {
        return false;
    }
    // Pick the smallest baked size that is at least the requested scale: scaling a bitmap
    // font down looks better than scaling it up.
    const auto [selected, selected_scale] = SelectPlatformFont(*io.Fonts, scale);
    if (selected == nullptr) {
        return false;
    }
    const float desired_font_scale = selected->FontSize > 0.0f
        ? kFontSizePixels / selected->FontSize : 1.0f / selected_scale;
    if (io.FontDefault == selected &&
        std::abs(selected->Scale - desired_font_scale) <= 0.0001f &&
        std::abs(io.FontGlobalScale - scale) <= 0.0001f) return true;
    io.FontDefault = selected;
    selected->Scale = desired_font_scale;
    io.FontGlobalScale = scale;
    ApplyPlatformUiStyle();
    return true;
}

ImFont* PlatformUiFontForPixelSize(const float size_pixels) noexcept {
    // WHY THIS EXISTS: ImDrawList::AddText(font, font_size, ...) renders `font`'s RASTERISED
    // glyphs scaled by `font_size / font->FontSize`.  ImGui has no vector text, so passing a
    // `font_size` larger than the bake it was rasterised at MAGNIFIES A BITMAP -- and bitmap
    // magnification of CJK, whose strokes are already one or two pixels wide at 13px, does not
    // look like "bigger text", it looks like "blurry text".  That was the reported symptom.
    //
    // The atlas already holds five bakes of the same two font files (Latin + merged CJK):
    // kFontBakeScales * kFontSizePixels = 13, 16.25, 19.5, 22.75 and 26 pixels.  So ANY request
    // up to 26px is answered by the smallest bake that is at least that large and drawn with a
    // ratio <= 1.0 -- a DOWNSCALE, which stays crisp.  Only a request beyond the largest bake
    // has to magnify, which is why the caller's range stops at 2.0.
    //
    // Rounding UP is the whole trick: 20.8px answered by the 22.75px bake is a 0.914 ratio.
    // Answering it with the 19.5px bake would be a 1.067 magnification and still soft.
    if (!std::isfinite(size_pixels) || size_pixels <= 0.0f || ImGui::GetCurrentContext() == nullptr)
        return nullptr;
    ImFontAtlas* atlas = ImGui::GetIO().Fonts;
    return atlas ? SelectPlatformFont(*atlas, size_pixels / kFontSizePixels).font : nullptr;
}

float PlatformUiBaseFontSize() noexcept { return kFontSizePixels; }

ImFont* PlatformUiFontForScale(const float scale) noexcept {
    if (!std::isfinite(scale) || scale <= 0.0f || ImGui::GetCurrentContext() == nullptr)
        return nullptr;
    ImGuiIO& io = ImGui::GetIO();
    if (io.Fonts == nullptr) return nullptr;
    const auto selected = SelectPlatformFont(*io.Fonts, scale - 0.001f);
    return selected.font != nullptr ? selected.font : io.FontDefault;
}

void ReleasePlatformUiFontAtlas(const PlatformUiFontRetention retention) noexcept {
    if (ImGui::GetCurrentContext() == nullptr || ImGui::GetIO().Fonts == nullptr) return;
    ImGuiIO& io = ImGui::GetIO();
    io.Fonts->ClearTexData();
    if (retention != PlatformUiFontRetention::Minimal) return;
    // This fixed atlas will not be rebuilt. Drop the TTF payloads but keep
    // the small source descriptors: ClearInputData also discards their names,
    // and rasterized integer heights cannot recover fractional bake scales.
    for (auto& source : io.Fonts->Sources) {
        if (source.FontData && source.FontDataOwnedByAtlas) ImGui::MemFree(source.FontData);
        source.FontData = nullptr;
        source.FontDataSize = 0;
    }
    // Atlas setup already in progress keeps its own reference to the files.
    std::scoped_lock lock(g_font_cache_mutex);
    g_font_cache.clear();
}

ABC_NAMESPACE_END
