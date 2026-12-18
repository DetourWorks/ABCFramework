#include <abc/platform_ui_theme.hpp>
#include <string>
ABC_NAMESPACE_BEGIN
namespace { const std::string kHubPaletteName{ABC_TEXT(ABC_UI_HUB_PALETTE_ID)}; }
PlatformUiPalette ParsePlatformUiPalette(const std::string_view value) noexcept {
    // Unknown or removed preset names use Naiwa; other settings remain intact.
    if (value == "moss") return PlatformUiPalette::Moss;
    if (value == "aurora") return PlatformUiPalette::Aurora;
    if (value == "ember") return PlatformUiPalette::Ember;
    if (value == "paper") return PlatformUiPalette::Paper;
    if (value == kHubPaletteName) return PlatformUiPalette::Hub;
    if (value == "custom") return PlatformUiPalette::Custom;
    if (value == "naiwa") return PlatformUiPalette::Naiwa;
    return PlatformUiPalette::Naiwa;
}

std::string_view ToString(const PlatformUiPalette palette) noexcept {
    switch (palette) {
        case PlatformUiPalette::Moss: return "moss";
        case PlatformUiPalette::Aurora: return "aurora";
        case PlatformUiPalette::Ember: return "ember";
        case PlatformUiPalette::Paper: return "paper";
        case PlatformUiPalette::Custom: return "custom";
        case PlatformUiPalette::Hub: return kHubPaletteName;
        case PlatformUiPalette::Naiwa: return "naiwa";
    }
    return "naiwa";
}

ABC_NAMESPACE_END
