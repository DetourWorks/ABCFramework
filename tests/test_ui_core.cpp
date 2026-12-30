#include "test_harness.hpp"

#include <abc/i18n.hpp>
#include <abc/input_service.hpp>
#include <abc/menu_keys.hpp>
#include <abc/platform_notice.hpp>
#include <abc/platform_settings.hpp>
#include <abc/platform_ui_layout.hpp>
#include <abc/platform_ui_model.hpp>
#include <abc/plugin_scope.hpp>
#include <abc/plugin_ui_bridge.hpp>
#include <abc/ui_resource_decoder.hpp>
#include <abc/ui_resource_registry.hpp>

#if ABC_TEST_HAS_UI_SHELL
#include <abc/module_memory_service.hpp>
#include <abc/platform_host.hpp>
#include <abc/plugin_manager.hpp>
#include <imgui.h>
#endif

#include <array>
#include <atomic>
#include <cstdint>
#include <cstring>
#include <memory>
#include <vector>

namespace {
using namespace abc;
using namespace abc_test;

std::vector<std::uint8_t> MakeTestBmp2x2() {
    std::vector<std::uint8_t> bmp(14 + 40 + 16, 0);
    bmp[0] = 'B';
    bmp[1] = 'M';
    const std::uint32_t file_size = static_cast<std::uint32_t>(bmp.size());
    const std::uint32_t pixel_off = 14 + 40;
    std::memcpy(bmp.data() + 2, &file_size, 4);
    std::memcpy(bmp.data() + 10, &pixel_off, 4);
    const std::uint32_t hdr_size = 40;
    const std::int32_t width = 2;
    const std::int32_t height = 2;
    const std::uint16_t planes = 1;
    const std::uint16_t bpp = 32;
    std::memcpy(bmp.data() + 14, &hdr_size, 4);
    std::memcpy(bmp.data() + 18, &width, 4);
    std::memcpy(bmp.data() + 22, &height, 4);
    std::memcpy(bmp.data() + 26, &planes, 2);
    std::memcpy(bmp.data() + 28, &bpp, 2);
    for (std::size_t i = 0; i < 4; ++i) {
        const std::size_t p = pixel_off + i * 4;
        bmp[p + 0] = 0x00;
        bmp[p + 1] = 0x00;
        bmp[p + 2] = 0xFF;
        bmp[p + 3] = 0xFF;
    }
    return bmp;
}

// ---------------------------------------------------------------------------
// 1. InputService hotkey registration, edge detection & UI capture arbitration
// ---------------------------------------------------------------------------
ABC_TEST(input_service_hotkeys_and_capture_arbitration) {
    auto ledger = std::make_shared<ResourceLedger>();
    auto scope = std::make_shared<PluginScope>(ledger, "abc.test.input", 1);

    std::atomic<int> fired{0};
    InputService input([](std::string, std::uint64_t, std::function<void()> cb) {
        cb();
    });

    constexpr InputKey kKeyF5 = VK_F5;
    HotkeySpec spec{};
    spec.id = "test.hotkey.f5";
    spec.trigger = InputControl::ForKey(kKeyF5);
    spec.modifiers = ToMask(InputModifier::None);
    spec.consume_game_input = true;
    const auto reg = input.RegisterHotkey(scope, spec, [&](const HotkeyEvent&) {
        fired.fetch_add(1);
    });
    REQUIRE(static_cast<bool>(reg) && input.HotkeyCount() == 1);

    InputFrameState f1{};
    static_cast<void>(input.AdvanceFrame(f1, {}));
    REQUIRE(fired.load() == 0);

    InputFrameState f2{};
    f2.keys[kKeyF5] = true;
    static_cast<void>(input.AdvanceFrame(f2, {}));
    REQUIRE(fired.load() == 1);
    REQUIRE(input.ConsumesGameKey(kKeyF5, ToMask(InputModifier::None), {}));

    static_cast<void>(input.AdvanceFrame(f1, {}));

    InputUiCaptureState ui_cap{};
    ui_cap.flags = ToFlags(InputCaptureFlag::Keyboard);
    static_cast<void>(input.AdvanceFrame(f2, ui_cap));
    REQUIRE(fired.load() == 1);

    REQUIRE(input.ReleaseHotkey(scope, reg.handle));
    REQUIRE(input.HotkeyCount() == 0);
}

// ---------------------------------------------------------------------------
// 2. WIC image decoding
// ---------------------------------------------------------------------------
ABC_TEST(ui_resource_wic_decode) {
    const auto bmp = MakeTestBmp2x2();
    const auto decoded = DecodeUiImageRgba8(bmp);
    REQUIRE(decoded.Ok());
    REQUIRE(decoded.image.width == 2 && decoded.image.height == 2);
    REQUIRE(decoded.image.pixels.size() == 2u * 2u * 4u);
    REQUIRE(decoded.image.pixels[0] == 0xFF && decoded.image.pixels[1] == 0x00 &&
            decoded.image.pixels[2] == 0x00 && decoded.image.pixels[3] == 0xFF);
}

// ---------------------------------------------------------------------------
// 3. PlatformSettings revision/validation/persistence & PlatformNotice
// ---------------------------------------------------------------------------
ABC_TEST(platform_settings_and_notice_persistence) {
    Sandbox sb("abc-ui-settings");
    fs::create_directories(sb.root / "config");

    {
        PlatformSettingsStore store(sb.root);
        REQUIRE(store.Start());
        const auto s0 = store.Snapshot();
        REQUIRE(s0.ready && s0.revision >= 1);

        auto next = s0.values;
        next.interface_scale_percent = 150;
        next.advanced_developer_mode = true;
        const auto r1 = store.Apply({s0.revision, next});
        CHECK_MSG(r1.Applied(), r1.message);

        const auto stale = store.Apply({s0.revision, next});
        REQUIRE(stale.code == PlatformSettingsApplyCode::RevisionConflict);

        auto invalid = r1.snapshot.values;
        invalid.interface_scale_percent = 999;
        const auto bad = store.Apply({r1.snapshot.revision, invalid});
        REQUIRE(bad.code == PlatformSettingsApplyCode::ValidationFailed);

        REQUIRE(store.RecordNoticeAcceptance(kPlatformNoticeVersion));
    }

    {
        PlatformSettingsStore reloaded(sb.root);
        REQUIRE(reloaded.Start());
        const auto snap = reloaded.Snapshot();
        REQUIRE(snap.ready);
        REQUIRE(snap.values.interface_scale_percent == 150);
        REQUIRE(snap.values.advanced_developer_mode == true);
        REQUIRE(snap.values.interface_notice_accepted_version == kPlatformNoticeVersion);
    }
}

// ---------------------------------------------------------------------------
// 3b. Extended virtual key naming (bit 24 avoids Insert/Delete -> Num 0/Del)
// ---------------------------------------------------------------------------
ABC_TEST(extended_virtual_key_name_resolution) {
    constexpr LONG kExtendedBit = 1L << 24;
    for (const std::uint32_t key : {
             VK_LEFT, VK_RIGHT, VK_UP, VK_DOWN, VK_HOME, VK_END, VK_PRIOR, VK_NEXT,
             VK_INSERT, VK_DELETE, VK_RCONTROL, VK_RMENU, VK_NUMLOCK, VK_DIVIDE,
             VK_LWIN, VK_RWIN, VK_APPS}) {
        REQUIRE(IsExtendedVirtualKey(key));
        REQUIRE((VirtualKeyNameLParam(key) & kExtendedBit) != 0);
    }
    for (const std::uint32_t key : {
             static_cast<std::uint32_t>(VK_NUMPAD0),
             static_cast<std::uint32_t>(VK_DECIMAL),
             static_cast<std::uint32_t>('A')}) {
        REQUIRE(!IsExtendedVirtualKey(key));
        REQUIRE((VirtualKeyNameLParam(key) & kExtendedBit) == 0);
    }
    const auto insert_name = ResolveVirtualKeyNameUtf8(VK_INSERT);
    const auto num0_name = ResolveVirtualKeyNameUtf8(VK_NUMPAD0);
    REQUIRE(insert_name.has_value() && !insert_name->empty());
    REQUIRE(num0_name.has_value() && !num0_name->empty());
    REQUIRE(*insert_name != *num0_name);

    const auto delete_name = ResolveVirtualKeyNameUtf8(VK_DELETE);
    const auto num_del_name = ResolveVirtualKeyNameUtf8(VK_DECIMAL);
    REQUIRE(delete_name.has_value() && !delete_name->empty());
    REQUIRE(num_del_name.has_value() && !num_del_name->empty());
    REQUIRE(*delete_name != *num_del_name);
}

#if ABC_TEST_HAS_UI_SHELL
// ---------------------------------------------------------------------------
// 4. PlatformHost ImGui shell offscreen initialize -> draw -> flush -> shutdown
// ---------------------------------------------------------------------------
ABC_TEST(platform_host_offscreen_shell_lifecycle) {
    Sandbox sb("abc-ui-shell");
    const fs::path runtime_root = sb.root / "runtime";
    const fs::path plugins_dir = runtime_root / "plugins";
    fs::create_directories(plugins_dir);

    auto translator = ParseHostCatalog(Locale::EnUs).translator;
    std::shared_ptr<PluginManager> manager(new PluginManager(
        runtime_root, plugins_dir, CreateCoreMemoryServices(), {}, {}, {}, {}, {}, {}, {}, {},
        [](HotkeyDispatcher d) { return CreatePluginUiServices(std::move(d)); }));
    manager->SetTranslator(translator);
    manager->LoadAll();

    PlatformSettingsStore settings(runtime_root);
    REQUIRE(settings.Start());

    PlatformDiagnostics diag{};
    diag.translator = translator;
    diag.settings_snapshot = [&]() { return settings.Snapshot(); };
    diag.settings_apply = [&](const PlatformSettingsApplyRequest& req) { return settings.Apply(req); };
    diag.settings_record_notice = [&](std::uint32_t v) { return settings.RecordNoticeAcceptance(v); };
    diag.settings_record_notice_scroll = [&](std::uint32_t v) { return settings.RecordNoticeScrollCompletion(v); };
    diag.lifecycle_post = [](std::function<void()> fn) -> std::uint32_t {
        fn();
        return ERROR_SUCCESS;
    };
    diag.lifecycle_invoke = [](std::function<void()> fn) -> std::uint32_t {
        fn();
        return ERROR_SUCCESS;
    };
    diag.lifecycle_drain = [](std::chrono::milliseconds) { return true; };

    ImGuiContext* ctx = ImGui::CreateContext();
    REQUIRE(ctx != nullptr);
    ImGui::SetCurrentContext(ctx);
    ImGuiIO& io = ImGui::GetIO();
    io.DisplaySize = ImVec2(1280.0f, 720.0f);
    io.DeltaTime = 1.0f / 60.0f;
    unsigned char* pixels = nullptr;
    int w = 0, h = 0;
    io.Fonts->GetTexDataAsRGBA32(&pixels, &w, &h);
    io.Fonts->SetTexID(static_cast<ImTextureID>(1));

    REQUIRE(InitializePlatformUi(*manager, diag, manager));
    for (int frame = 0; frame < 4; ++frame) {
        PreparePlatformUiResources();
        ImGui::NewFrame();
        DrawPlatformUi();
        ImGui::Render();
        FlushPlatformUiActions();
    }
    REQUIRE(ShutdownPlatformUi());

    ImGui::DestroyContext(ctx);
    REQUIRE(manager->StopForRuntime(3000ms));
}
#endif

}  // namespace

ABC_TEST_MAIN()
