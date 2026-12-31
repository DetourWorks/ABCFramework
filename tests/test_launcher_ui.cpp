#include "test_harness.hpp"

#include <abc/launcher_ui/desktop_surface.hpp>
#include <abc/launcher_ui/launcher_config.hpp>
#include <abc/platform_notice.hpp>

#include <cmath>
#include <string>

namespace {
using namespace abc;
using namespace abc::launcher_ui;
using namespace abc_test;

bool Near(float a, float b, float eps = 0.01f) {
    return std::fabs(a - b) <= eps;
}

ABC_TEST(launcher_ui_frame_rate_preset_snapping) {
    REQUIRE(LauncherFrameRatePreset(1.0) == 30);
    REQUIRE(LauncherFrameRatePreset(30.0) == 30);
    REQUIRE(LauncherFrameRatePreset(58.0) == 60);
    REQUIRE(LauncherFrameRatePreset(119.0) == 120);
    REQUIRE(LauncherFrameRatePreset(200.0) == 144);
}

ABC_TEST(launcher_ui_config_client_map_semantics) {
    LauncherConfig cfg;
    REQUIRE(cfg.FindClient("missing") == nullptr);
    auto& jp = cfg.ForClient("jp");
    jp.game_directory = L"D:\\GameJP";
    jp.launcher_executable_approved = true;
    REQUIRE(cfg.FindClient("jp") != nullptr);
    REQUIRE(cfg.FindClient("jp")->game_directory == L"D:\\GameJP");
    REQUIRE(cfg.FindClient("jp")->launcher_executable_approved);
}

ABC_TEST(launcher_ui_config_roundtrip_and_session_approval_not_persisted) {
    Sandbox box("abc-launcher-cfg");
    const auto path = DefaultLauncherConfigPath(box.root);
    REQUIRE(!path.empty());
    REQUIRE(path.filename().wstring().find(L"Launcher.json") != std::wstring::npos);

    // Missing file returns loaded=false with requested default_theme.
    const auto missing = LoadLauncherConfig(path, "naiwa");
    REQUIRE(!missing.loaded);
    REQUIRE(missing.win32_error == ERROR_FILE_NOT_FOUND);
    REQUIRE(missing.config.theme == "naiwa");

    LauncherConfig cfg;
    cfg.selected_client = "japan";
    cfg.skip_official_launcher = false;
    cfg.close_after_attach = true;
    cfg.compatibility_mode = true;
    cfg.theme = "naiwa";
    cfg.language = "zh-CN";
    cfg.artwork = {"custom.png", 2, 0.75f};
    cfg.custom_colors.accent = {1.0f, 0.5f, 0.0f, 1.0f};
    cfg.frame_rate_limit = 120;
    cfg.update = {false, "https://example.com/releases", "1.2.3"};
    auto& jp = cfg.ForClient("japan");
    jp.game_directory = L"D:\\Azur\\JP";
    jp.launcher_executable = L"D:\\Azur\\JP\\launcher.exe";
    jp.launcher_executable_approved = true;  // session-only flag!

    const auto saved = SaveLauncherConfig(path, cfg);
    REQUIRE(saved.Ok());

    const auto loaded = LoadLauncherConfig(path, "paper");
    REQUIRE(loaded.loaded);
    REQUIRE(loaded.config.selected_client == "japan");
    REQUIRE(!loaded.config.skip_official_launcher);
    REQUIRE(loaded.config.close_after_attach);
    REQUIRE(loaded.config.compatibility_mode);
    REQUIRE(loaded.config.theme == "naiwa");
    REQUIRE(loaded.config.language == "zh-CN");
    REQUIRE(loaded.config.artwork.background == "custom.png");
    REQUIRE(loaded.config.artwork.background_mode == 2);
    REQUIRE(Near(loaded.config.artwork.surface_opacity, 0.75f));
    REQUIRE(Near(loaded.config.custom_colors.accent.red, 1.0f));
    REQUIRE(Near(loaded.config.custom_colors.accent.green, 0.5f));
    REQUIRE(loaded.config.frame_rate_limit == 120);
    REQUIRE(!loaded.config.update.auto_check);
    REQUIRE(loaded.config.update.endpoint == "https://example.com/releases");
    REQUIRE(loaded.config.update.skipped_version == "1.2.3");
    const auto* loaded_jp = loaded.config.FindClient("japan");
    REQUIRE(loaded_jp != nullptr);
    REQUIRE(loaded_jp->game_directory == L"D:\\Azur\\JP");
    REQUIRE(loaded_jp->launcher_executable == L"D:\\Azur\\JP\\launcher.exe");
    // Session-only approval flag must NEVER persist to disk.
    REQUIRE(!loaded_jp->launcher_executable_approved);
}

ABC_TEST(launcher_ui_config_rejects_corrupt_and_legacy_fallback) {
    Sandbox box("abc-launcher-corrupt");
    const auto corrupt = box.root / L"corrupt.json";
    WriteFile(corrupt, "{not valid json");
    const auto bad = LoadLauncherConfig(corrupt, "paper");
    REQUIRE(!bad.loaded);
    REQUIRE(bad.win32_error == ERROR_INVALID_DATA);
    REQUIRE(bad.config.theme == "paper");

    const auto legacy = box.root / L"legacy.json";
    WriteFile(legacy, R"({"gameDirectory":"D:\\OldGame","theme":"nonexistent-theme"})");
    const auto leg = LoadLauncherConfig(legacy, "naiwa");
    REQUIRE(leg.loaded);
    REQUIRE(leg.config.theme == "naiwa");
    REQUIRE(leg.config.FindClient("default") != nullptr);
    REQUIRE(leg.config.FindClient("default")->game_directory == L"D:\\OldGame");
}

ABC_TEST(launcher_ui_release_notes_markdown_subset) {
    const std::string md =
        "## 3.2.1 (2026-12-20)\n"
        "### Features\n"
        "- (auto-drive) Add **MCP** route [docs](https://example.com)\n"
        "---\n";
    const auto doc = ParseNoticeMarkdown(md, 0);
    REQUIRE(doc.blocks.size() == 4);
    REQUIRE(doc.blocks[0].kind == NoticeBlockKind::Subheading);
    REQUIRE(doc.blocks[1].kind == NoticeBlockKind::Subheading);
    REQUIRE(doc.blocks[2].kind == NoticeBlockKind::Bullet);
    REQUIRE(doc.blocks[3].kind == NoticeBlockKind::Separator);

    bool saw_emphasis = false;
    bool saw_link = false;
    for (const auto& run : doc.blocks[2].runs) {
        if (run.style == NoticeRunStyle::Emphasis && run.text == "MCP") saw_emphasis = true;
        if (run.style == NoticeRunStyle::Link && run.url == "https://example.com") saw_link = true;
    }
    REQUIRE(saw_emphasis);
    REQUIRE(saw_link);
}

}  // namespace

ABC_TEST_MAIN()
