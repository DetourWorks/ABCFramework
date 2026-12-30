#include <abc/render/embedded_host.hpp>
#include "font_pixels.hpp"
#include "font_recovery.hpp"
#include <abc/render/embedded_ime.hpp>
#include <abc/render_config.hpp>
#include <abc/host_ui_service.hpp>
#include <abc/embedded_ui.hpp>
#include <abc/platform_ui_theme.hpp>
#include <abc/prepared_font_atlas.hpp>
#include <abc/liquid_glass.hpp>
#include <imgui.h>
#include <backends/imgui_impl_win32.h>
#include <algorithm>
#include <compressapi.h>
#include <new>

#include <sstream>
#include <utility>

#pragma comment(lib, "cabinet.lib")

ABC_NAMESPACE_BEGIN
namespace render {
EmbeddedState::EmbeddedState() : ime(std::make_unique<EmbeddedImeContext>()) {}
EmbeddedState::~EmbeddedState() = default;
RenderIdentity DefaultRenderIdentity() {
    return {ABC_TEXT(ABC_RENDER_PLATFORM_LOG_FILE_W), ABC_TEXT(ABC_RENDER_IMGUI_INI_FILE_W),
            ABC_TEXT(ABC_RENDER_IME_MESSAGE_W), ABC_TEXT(ABC_RENDER_DISCOVERY_WINDOW_CLASS_W),
            ABC_TEXT(ABC_RENDER_HOOK_OWNER), ABC_TEXT(ABC_RENDER_GAME_EXTENSION_METRIC)};
}
EmbeddedHostPolicy DefaultEmbeddedHostPolicy() noexcept {
    return {ABC_RENDER_USE_IME != 0,
            ABC_RENDER_POLLING_INTEREST_INPUT != 0,
            ABC_RENDER_SKIP_HIDDEN_UI != 0,
            ABC_RENDER_POLL_IMGUI_INPUT_EVERY_FRAME != 0,
            ABC_RENDER_WAIT_FOR_VISIBLE_PROCESS_WINDOW != 0,
            ABC_RENDER_PROGRESS_DIAGNOSTICS != 0};
}
void ReportEmbeddedGate(const EmbeddedState &owner, const char *reason, const std::string &detail,
                        const char *prefix) noexcept {
    try {
        auto &state = const_cast<EmbeddedState &>(owner);
        std::string message = std::string(prefix) + reason;
        if (!detail.empty())
            message += " (" + detail + ")";
        {
            std::unique_lock lock(state.diagnostic_mutex, std::try_to_lock);
            if (!lock.owns_lock() || state.reported_gates.size() >= 512 ||
                !state.reported_gates.insert(message).second)
                return;
            if (state.pending_diagnostics.size() < 128)
                state.pending_diagnostics.push_back(message);
        }
        if (state.diagnostics.logger) {
            LogDetails d;
            d.thread_domain = LogThreadDomain::Render;
            d.event_id = "embedded.gate";
            static_cast<void>(state.diagnostics.logger->Log(LogLevel::Warning, "embedded-renderer",
                                                            message, std::move(d)));
        }
    } catch (...) {
    }
}
void ReportRenderEvent(const EmbeddedState &state, const char *event, const char *message,
                       HRESULT result) noexcept {
    if (!state.diagnostics.logger)
        return;
    try {
        LogDetails d;
        d.thread_domain = LogThreadDomain::Render;
        d.event_id = event;
        if (state.backend)
            state.backend->AppendRenderEventFields(d);
        d.fields.push_back({"submissions", std::to_string(state.execute_hook_calls.load())});
        d.fields.push_back({"menu_collapsed", HostUiMenusCollapsed() ? "1" : "0"});
        d.fields.push_back({"all_hidden", HostUiAllHidden() ? "1" : "0"});
        if (FAILED(result))
            d.fields.push_back({"hresult", std::to_string(result)});
        static_cast<void>(
            state.diagnostics.logger->Log(LogLevel::Info, "render", message, std::move(d)));
    } catch (...) {
    }
}
void UpdateOutputArea(EmbeddedState &state) {
    RECT output_rect{};
    if (state.window != nullptr && GetClientRect(state.window, &output_rect)) {
        const LONG width = (std::max)(0L, output_rect.right - output_rect.left);
        const LONG height = (std::max)(0L, output_rect.bottom - output_rect.top);
        state.selected_area =
            static_cast<std::uint64_t>(width) * static_cast<std::uint64_t>(height);
    }
}

void UpdateMenuCursor(EmbeddedState &state, bool active) {
    ImGuiIO &io = ImGui::GetIO();
    io.MouseDrawCursor = active;
    if (active) {
        io.ConfigFlags &= ~ImGuiConfigFlags_NoMouse;
    } else {
        io.ConfigFlags |= ImGuiConfigFlags_NoMouse;
    }
    if (!active && !state.menu_cursor_active)
        return;
    // Clipping affects the desktop, including other applications. A hidden
    // or unfocused host must neither release nor restore their mouse state.
    const bool focused = state.window != nullptr && GetForegroundWindow() == state.window;
    if (active && focused) {
        RECT clip{};
        const bool known = GetClipCursor(&clip) != FALSE;
        const LONG x = GetSystemMetrics(SM_XVIRTUALSCREEN);
        const LONG y = GetSystemMetrics(SM_YVIRTUALSCREEN);
        const RECT desktop{x, y, x + GetSystemMetrics(SM_CXVIRTUALSCREEN),
                          y + GetSystemMetrics(SM_CYVIRTUALSCREEN)};
        const bool restricted = known && !EqualRect(&clip, &desktop);
        if (!state.menu_cursor_active) {
            io.ClearEventsQueue();
            io.ClearInputMouse();
            state.previous_capture = GetCapture();
            state.previous_cursor_clip = clip;
            state.cursor_clip_saved = restricted;
            if (state.previous_capture != nullptr)
                ReleaseCapture();
            state.menu_cursor_active = true;
        }
        // The host can reapply its clip at any time. Leave an already free
        // cursor alone instead of changing system state on every Present.
        if (restricted)
            ClipCursor(nullptr);
        return;
    }
    if (!state.menu_cursor_active)
        return;
    io.ClearEventsQueue();
    io.ClearInputKeys();
    io.ClearInputMouse();
    if (focused && state.cursor_clip_saved)
        ClipCursor(&state.previous_cursor_clip);
    if (focused && state.previous_capture != nullptr && IsWindow(state.previous_capture)) {
        SetCapture(state.previous_capture);
    }
    state.previous_capture = nullptr;
    state.cursor_clip_saved = false;
    state.menu_cursor_active = false;
    // The game owns the native cursor once menu capture ends. Synthesizing a
    // cursor message here races its WndProc and causes visible flicker.
}

std::string DescribeSwapChainApi(IDXGISwapChain *swap_chain) {
    if (swap_chain == nullptr)
        return "swapChain=null";
    std::string description = "api=";
    void *probe{};
    const auto query = [&](const IID &id) {
        probe = nullptr;
        return SUCCEEDED(swap_chain->GetDevice(id, &probe)) && probe != nullptr;
    };
    if (query(IID{0x189819f1, 0x1db6, 0x4b57, {0xbe, 0x54, 0x18, 0x21, 0x33, 0x9b, 0x85, 0xf7}})) {
        description += "d3d12";
    } else if (query(IID{
                   0xdb6f6ddb, 0xac77, 0x4e88, {0x82, 0x53, 0x81, 0x9d, 0xf9, 0xbb, 0xf1, 0x40}})) {
        description += "d3d11";
    } else if (query(IID{
                   0x9b7e4c0f, 0x342c, 0x4106, {0xa1, 0x9f, 0x4f, 0x27, 0x04, 0xf6, 0x89, 0xf0}})) {
        // ID3D10Device1.
        description += "d3d10";
    } else {
        description += "unknown";
    }
    if (probe != nullptr)
        static_cast<IUnknown *>(probe)->Release();
    DXGI_SWAP_CHAIN_DESC layout{};
    if (SUCCEEDED(swap_chain->GetDesc(&layout))) {
        description += " buffers=" + std::to_string(layout.BufferCount) +
                       " format=" + std::to_string(static_cast<int>(layout.BufferDesc.Format)) +
                       " windowed=" + std::to_string(layout.Windowed ? 1 : 0);
    }
    return description;
}

std::uint64_t ValidateOutputWindow(const EmbeddedState &state, HWND window) {
    DWORD output_process{};
    GetWindowThreadProcessId(window, &output_process);
    RECT output_rect{};
    GetClientRect(window, &output_rect);
    const LONG width = output_rect.right - output_rect.left;
    const LONG height = output_rect.bottom - output_rect.top;
    if (output_process != GetCurrentProcessId() || !IsWindowVisible(window) || width < 640 ||
        height < 360) {
        ReportEmbeddedGate(state, "output window rejected",
                           "process=" + std::to_string(output_process) +
                               " visible=" + std::to_string(IsWindowVisible(window) ? 1 : 0) +
                               " size=" + std::to_string(width) + "x" + std::to_string(height));
        return 0;
    }
    return static_cast<std::uint64_t>(width) * static_cast<std::uint64_t>(height);
}

namespace {
// Only the immutable, worker-built host atlas can reuse its raster after
// device invalidation. Plugin atlases have their own texture and lifetime.
struct HostFontAtlas final : ImFontAtlas {
    inline static char tag{};
    PreparedFontInputs inputs;
    std::unique_ptr<unsigned char[]> packed;
    std::size_t packed_size{};
    int width{}, height{};

    HostFontAtlas() { UserData = &tag; }

    void SavePixels() noexcept {
        // Stay within the space saved by sharing font files. A missing or
        // poorly compressible raster falls back to rebuilding from sources.
        const auto size = static_cast<std::size_t>(TexWidth) * TexHeight;
        const auto capacity = (std::min)(size / 2, std::size_t{16} << 20);
        if (!TexPixelsAlpha8 || !capacity) return;
        std::unique_ptr<unsigned char[]> buffer(new (std::nothrow) unsigned char[capacity]);
        COMPRESSOR_HANDLE encoder{};
        if (!buffer || !CreateCompressor(COMPRESS_ALGORITHM_XPRESS_HUFF, nullptr, &encoder)) return;
        const bool saved = Compress(encoder, TexPixelsAlpha8, size, buffer.get(), capacity, &packed_size);
        CloseCompressor(encoder);
        if (!saved) return;
        packed = std::move(buffer);
        width = TexWidth;
        height = TexHeight;
    }

    static bool RestorePixels(ImFontAtlas& atlas, bool alpha_only = false) noexcept {
        if (atlas.UserData != &tag || !atlas.IsBuilt()) return false;
        const auto& host = static_cast<const HostFontAtlas&>(atlas);
        if (!host.packed || host.width != atlas.TexWidth || host.height != atlas.TexHeight) return false;
        DECOMPRESSOR_HANDLE decoder{};
        if (!CreateDecompressor(COMPRESS_ALGORITHM_XPRESS_HUFF, nullptr, &decoder)) return false;
        const auto count = static_cast<std::size_t>(host.width) * host.height;
        const auto bytes = alpha_only ? count : count * sizeof(unsigned int);
        auto* pixels = static_cast<unsigned char*>(ImGui::MemAlloc(bytes));
        // For a direct upload, expand in place from the last quarter. DX11
        // strip uploads consume the decoded alpha bytes without expansion.
        auto* alpha = pixels ? pixels + bytes - count : nullptr;
        std::size_t written{};
        const bool ready = alpha && Decompress(decoder, host.packed.get(), host.packed_size,
            alpha, count, &written) && written == count;
        CloseDecompressor(decoder);
        if (!ready) {
            ImGui::MemFree(pixels);
            return false;
        }
        if (alpha_only) {
            atlas.TexPixelsAlpha8 = pixels;
        } else {
            atlas.TexPixelsRGBA32 = reinterpret_cast<unsigned int*>(pixels);
            detail::ExpandFontPixels(atlas.TexPixelsRGBA32, alpha, count);
        }
        return true;
    }
};
}  // namespace

void PrepareHostFontAtlas(EmbeddedState &state) {
    // The worker has exclusive ownership until rendering starts, and never
    // creates or switches a context. Compression never runs during Present.
    auto fonts = std::make_shared<HostFontAtlas>();
    if (!PopulatePreparedPlatformUiFontAtlas(*fonts, state.root, fonts->inputs))
        ReportEmbeddedGate(state, "prepared font sources incomplete");
    if (!fonts->Build()) return;
    fonts->SavePixels();
    if (!detail::PrepareFontPixels(*fonts)) {
        if (state.backend && state.backend->Data(EmbeddedRenderApi::D3D11) &&
            !state.backend->Data(EmbeddedRenderApi::D3D12)) {
            state.prepared_fonts = std::move(fonts);
            return;
        }
        // The previous device can still hold its upload allocation on restart.
        // Free the alpha bitmap before expanding the saved raster in place.
        if (!fonts->packed) return;
        fonts->ClearTexData();
        if (!HostFontAtlas::RestorePixels(*fonts)) return;
    }
    state.prepared_fonts = std::move(fonts);
}

bool InitializeHostImGui(EmbeddedState &state) {
    if (state.graphics_retirement_requested.load(std::memory_order_acquire)) {
        ReportEmbeddedGate(state, "ImGui initialization deferred: graphics retirement pending");
        return false;
    }
    IMGUI_CHECKVERSION();
    if (!state.prepared_fonts) {
        // The fallback path must share the same input files even when the
        // worker could not allocate the upload buffer during startup.
        auto fonts = std::make_shared<HostFontAtlas>();
        if (!PopulatePreparedPlatformUiFontAtlas(*fonts, state.root, fonts->inputs))
            ReportEmbeddedGate(state, "prepared font sources incomplete");
        state.prepared_fonts = std::move(fonts);
    }
    state.imgui_context = ImGui::CreateContext(state.prepared_fonts.get());
    if (!state.imgui_context) {
        ReportEmbeddedGate(state, "ImGui context creation failed");
        return false;
    }
    auto &io = ImGui::GetIO();
    io.FontDefault = io.Fonts->Fonts.front();
    static_cast<void>(ApplyPlatformUiFontScale(1.0f));
    io.ConfigFlags |= ImGuiConfigFlags_NavEnableKeyboard | ImGuiConfigFlags_NoMouseCursorChange;
    io.IniFilename = nullptr;
    io.LogFilename = nullptr;
    const auto ini = state.imgui_ini_snapshot.load(std::memory_order_acquire);
    if (ini && !ini->empty())
        ImGui::LoadIniSettingsFromMemory(ini->data(), ini->size());
    state.win32_initialized = ImGui_ImplWin32_Init(state.window);
    if (!state.win32_initialized)
        ReportEmbeddedGate(state, "ImGui Win32 backend initialization failed");
    return state.win32_initialized;
}
void CaptureImGuiSettings(EmbeddedState &state) noexcept {
    try {
        if (!state.imgui_context || ImGui::GetCurrentContext() != state.imgui_context)
            return;
        std::size_t size{};
        const char *data = ImGui::SaveIniSettingsToMemory(&size);
        if (data) {
            const auto previous = state.imgui_ini_snapshot.load(std::memory_order_acquire);
            if (!previous || previous->size() != size ||
                previous->compare(0, previous->size(), data, size) != 0)
                state.imgui_ini_snapshot.store(std::make_shared<const std::string>(data, size),
                                               std::memory_order_release);
        }
        ImGui::GetIO().WantSaveIniSettings = false;
    } catch (...) {
    }
}
void FeedPolledInput(const EmbeddedState &state) noexcept {
    if (state.window == nullptr)
        return;
    ImGuiIO &io = ImGui::GetIO();
    POINT cursor{};
    if (GetCursorPos(&cursor) && ScreenToClient(state.window, &cursor)) {
        io.AddMousePosEvent(static_cast<float>(cursor.x), static_cast<float>(cursor.y));
    }
    const bool foreground = GetForegroundWindow() == state.window;
    io.AddFocusEvent(foreground);
    if (!foreground)
        return;
    struct PolledButton {
        int virtual_key;
        int imgui_button;
    };
    constexpr std::array<PolledButton, 5> buttons{
        {{VK_LBUTTON, 0}, {VK_RBUTTON, 1}, {VK_MBUTTON, 2}, {VK_XBUTTON1, 3}, {VK_XBUTTON2, 4}}};
    for (const PolledButton &button : buttons) {
        if (!state.policy.poll_imgui_input_every_frame && button.imgui_button >= 3)
            continue;
        const bool down = (GetAsyncKeyState(button.virtual_key) & 0x8000) != 0;
        io.AddMouseButtonEvent(button.imgui_button, down);
    }
}

float HostDpiScale(const HWND window) noexcept {
    if (window == nullptr || !IsWindow(window))
        return 0.0F;
    const UINT dpi = GetDpiForWindow(window);
    return dpi == 0 ? 0.0F : static_cast<float>(dpi) / 96.0F;
}

void SynchronizeHostFontScale(EmbeddedState &state) noexcept {
    if (state.plugins == nullptr)
        return;
    const float scale = HostDpiScale(state.window);
    if (scale > 0.0F) {
        static_cast<void>(state.plugins->UiResources().SetHostFontScale(scale));
    }
}

std::uint64_t CaptureGeneration(const EmbeddedState &state) noexcept {
    if (!state.diagnostics.capture_generation)
        return 0;
    try {
        return state.diagnostics.capture_generation();
    } catch (...) {
        return 0;
    }
}

void NotifyRenderThread(const EmbeddedState &state, std::uint64_t capture_generation) noexcept {
    if (!state.diagnostics.render)
        return;
    try {
        state.diagnostics.render(capture_generation, GetCurrentThreadId());
    } catch (...) {
    }
}

void BindEmbeddedLifecycleInvoker(EmbeddedState &state) {
    {
        if (!state.lifecycle_invoker_bound) {
            const auto lifecycle_invoke = state.diagnostics.lifecycle_invoke;
            const auto lifecycle_post = state.diagnostics.lifecycle_post;
            const auto plugin_mutex = state.plugin_mutex;
            auto *const plugins = state.plugins;
            state.diagnostics.lifecycle_invoke =
                [lifecycle_invoke, plugin_mutex,
                 plugins](std::function<void()> operation) -> std::uint32_t {
                auto guarded = [plugin_mutex, plugins, operation = std::move(operation)]() mutable {
                    plugins->RunLifecycleOperation(*plugin_mutex, std::move(operation));
                };
                if (lifecycle_invoke)
                    return lifecycle_invoke(std::move(guarded));
                try {
                    guarded();
                    return ERROR_SUCCESS;
                } catch (...) {
                    return ERROR_UNHANDLED_EXCEPTION;
                }
            };
            state.diagnostics.lifecycle_post =
                [lifecycle_post, lifecycle_invoke, plugin_mutex,
                 plugins](std::function<void()> operation) -> std::uint32_t {
                auto guarded = [plugin_mutex, plugins, operation = std::move(operation)]() mutable {
                    plugins->RunLifecycleOperation(*plugin_mutex, std::move(operation));
                };
                if (lifecycle_post)
                    return lifecycle_post(std::move(guarded));
                if (lifecycle_invoke)
                    return lifecycle_invoke(std::move(guarded));
                try {
                    guarded();
                    return ERROR_SUCCESS;
                } catch (...) {
                    return ERROR_UNHANDLED_EXCEPTION;
                }
            };
            state.lifecycle_invoker_bound = true;
        }
    }
}
bool CompleteGraphicsInitialization(EmbeddedState &state,
                                    std::shared_ptr<UiResourceRenderBackend> resource_backend) {
    if (!InstallEmbeddedInput(state)) {
        // Losing the window procedure costs interactivity, not the overlay.
        // Tearing the renderer down here is what turned a recoverable input
        // problem into a completely dead platform: no UI service reaches the
        // plugins, so nothing renders and the hotkey never runs either.
        ReportEmbeddedGate(state,
                           "window procedure could not be hooked; overlay stays visible but "
                           "will not accept mouse or keyboard",
                           ("error=" + std::to_string(state.input_install_error)));
    }
    const auto plugin_owner = state.plugin_owner.lock();
    if (plugin_owner == nullptr || !ActivatePreparedPlatformUi(*state.plugins)) {
        // A quarantined owner still references the previous generation. Do
        // not mark this context as initialized or publish a second UI owner.
        state.graphics_retirement_state.store(RendererLifecycle::DeviceLost);
        state.graphics_retirement_requested.store(true);
        ReportEmbeddedGate(state, plugin_owner == nullptr ? "UI lifetime owner expired"
                                                         : "prepared UI activation unavailable");
        return false;
    }
    {
        std::unique_lock plugin_lock(*state.plugin_mutex, std::try_to_lock);
        if (!plugin_lock.owns_lock()) {
            state.graphics_retirement_requested.store(true, std::memory_order_release);
            ReportEmbeddedGate(state, "UI context publication deferred: plugin gate busy");
            return false;
        }
        state.plugins->SetImGuiContext(ImGui::GetCurrentContext());
    }
    state.platform_ui_initialized = true;
    if (!state.ui_services.Publish(EmbeddedUiServiceTable())) {
        state.graphics_retirement_state.store(RendererLifecycle::DeviceLost);
        state.graphics_retirement_requested.store(true);
        ReportEmbeddedGate(state, "UI service publication failed");
        return false;
    }

    if (resource_backend == nullptr) {
        state.graphics_retirement_state.store(RendererLifecycle::DeviceLost);
        state.graphics_retirement_requested.store(true);
        ReportEmbeddedGate(state, "UI resource render backend unavailable");
        return false;
    }
    bool ui_device_rebuilt{};
    {
        std::unique_lock plugin_lock(*state.plugin_mutex, std::try_to_lock);
        if (!plugin_lock.owns_lock()) {
            state.graphics_retirement_requested.store(true, std::memory_order_release);
            ReportEmbeddedGate(state, "UI device rebuild deferred: plugin gate busy");
            return false;
        }
        SynchronizeHostFontScale(state);
        state.plugins->SetUiResourceRenderBackend(resource_backend);

        state.plugins->SetUiService(EmbeddedUiServiceTable(), PluginManager::UiActivation::OnMaintenance);
        // The PluginManager owns logical font/texture generations. Do not
        // expose a fresh renderer generation until it has acknowledged the
        // current device generation.
        state.plugin_ui_device_active = true;
        ui_device_rebuilt = state.plugins->OnUiDeviceRebuilt();
    }
    if (!ui_device_rebuilt) {
        state.graphics_retirement_state.store(RendererLifecycle::DeviceLost);
        state.graphics_retirement_requested.store(true);
        ReportEmbeddedGate(state, "plugin UI device rebuild failed");
        return false;
    }
    state.renderer = RendererLifecycle::Ready;
    std::ostringstream message;
    message << "embedded=1 hwnd=" << state.window
            << " ui_generation=" << state.ui_services.Query().generation;
    if (state.diagnostics.logger != nullptr) {
        LogDetails details;
        details.thread_domain = LogThreadDomain::Render;
        details.event_id = "render.embedded_ready";
        static_cast<void>(state.diagnostics.logger->Log(LogLevel::Info, "render", message.str(),
                                                        std::move(details)));
    }
    // Also written to the plain platform log, which is where every abandoned
    // start-up above reports, so a successful one is visible in the same place.
    {
        std::ostringstream ready;
        const auto keys = state.CurrentMenuKeys();
        ready << "api=" << (state.render_api == EmbeddedRenderApi::D3D11 ? "d3d11" : "d3d12")
              << " hwnd=0x" << std::hex << reinterpret_cast<std::uintptr_t>(state.window)
              << std::dec << " toggleKey=" << keys.toggle << " hideAllKey=" << keys.hide_all
              << " configToggleKey=" << state.config.platform_toggle_key
              << " hotkeySource=" << (state.settings_keys ? "settings" : "config")
              << " inputHooked=" << (state.input_installed ? 1 : 0);
        ReportEmbeddedGate(state, "ready", ready.str(), "embedded overlay: ");
    }
    return true;
}

bool RetireHostUi(EmbeddedState &state, bool force) {
    static_cast<void>(force);
    if (!state.worker_graphics_cleanup) {
        // Every backend reaches this point only after its UI GPU submissions
        // have drained. A Render callback can request retirement but can never
        // run a lifecycle, input-window or quarantine drain itself.
        if (state.graphics_retirement_requested.load(std::memory_order_acquire) ||
            state.platform_ui_prepared || state.platform_ui_initialized || state.input_installed ||
            state.plugin_ui_device_active) {
            state.worker_ui_drain_ready = true;
            state.graphics_retirement_state.store(state.renderer.load(), std::memory_order_release);
            state.graphics_retirement_requested.store(true, std::memory_order_release);
            return false;
        }
        return true;
    }
    return !state.platform_ui_prepared && !state.platform_ui_initialized &&
           !state.input_installed && !state.plugin_ui_device_active;
}

bool ReleaseWorkerGraphics(EmbeddedState &state, RendererLifecycle final_state, bool force) {
    if (!state.backend)
        return false;
    {
        std::unique_lock lock(state.render_mutex, std::try_to_lock);
        if (!lock.owns_lock())
            return false;
        state.graphics_retirement_state.store(final_state, std::memory_order_release);
        state.graphics_retirement_requested.store(true, std::memory_order_release);
        state.worker_graphics_cleanup = false;
        state.worker_ui_drain_ready = false;
        const bool released = state.backend->ReleaseGraphics(state, final_state, force);
        // A cold backend may have no native device but still own a prepared UI.
        // A failed GPU drain must keep that owner's render resources alive.
        if (!released && !state.worker_ui_drain_ready)
            return false;
        state.renderer.store(final_state, std::memory_order_release);
    }

    // The retirement gate and the initial render-lock handoff exclude every UI
    // reader while Worker drains. Concurrent Resize/Present-result callbacks may
    // take render_mutex, but RetireHostUi refuses their teardown immediately.
    // These flags stay unchanged until each corresponding operation completes.
    state.ui_services.Withdraw(EmbeddedUiServiceTable());
    if (state.platform_ui_prepared || state.platform_ui_initialized) {
        if (force) {
            if (!QuarantinePlatformUi(std::chrono::milliseconds(100)))
                return false;
        } else if (!ShutdownPlatformUi()) {
            return false;
        }
    }
    if (state.plugins && PlatformUiQuarantined(state.plugins))
        return false;
    {
        std::unique_lock lock(*state.plugin_mutex, std::try_to_lock);
        if (!lock.owns_lock())
            return false;
        if (state.plugins) {
            // Lifecycle yields this mutex while a callback can still read its
            // UI table. Retry retirement just as for a contended plugin gate.
            if (state.plugins->PluginLoadStepInProgress()) return false;
            if (state.plugin_ui_device_active) {
                state.plugins->OnUiDeviceLost();
                state.plugin_ui_device_active = false;
            }
            state.plugins->SetUiResourceRenderBackend({});
            state.plugins->SetUiService(nullptr);
            state.plugins->SetImGuiContext(nullptr);
        }
    }
    if (!RestoreEmbeddedInput(state))
        return false;
    if (state.imgui_context && ImGui::GetCurrentContext() == state.imgui_context)
        UpdateMenuCursor(state, false);
    state.platform_ui_prepared = false;
    state.platform_ui_initialized = false;

    std::unique_lock lock(state.render_mutex, std::try_to_lock);
    if (!lock.owns_lock())
        return false;
    // DeviceLost has already detached plugin faces. Keep only the host's
    // immutable CPU atlas through destruction of the old ImGui context.
    std::shared_ptr<ImFontAtlas> host;
    if (!force && (final_state == RendererLifecycle::DeviceLost || final_state == RendererLifecycle::Cold) &&
        state.prepared_fonts && state.prepared_fonts->UserData == &HostFontAtlas::tag)
        host = state.prepared_fonts;
    const bool strips = state.render_api == EmbeddedRenderApi::D3D11;
    state.worker_graphics_cleanup = true;
    bool released{};
    try {
        released = state.backend->ReleaseGraphics(state, final_state, force);
    } catch (...) {
        state.worker_graphics_cleanup = false;
        throw;
    }
    state.worker_graphics_cleanup = false;
    lock.unlock();
    // The retirement gate remains closed until Worker publishes the next UI.
    // If decompression fails, let it prepare a fresh atlas from the sources.
    if (released && host && !state.prepared_fonts) {
        host->SetTexID(0);
        if (host->TexPixelsRGBA32 || host->TexPixelsAlpha8 || HostFontAtlas::RestorePixels(*host) ||
            (strips && HostFontAtlas::RestorePixels(*host, true)))
            state.prepared_fonts = std::move(host);
    }
    return released;
}
void ShutdownHostImGui(EmbeddedState &state) noexcept {
    if (state.imgui_context && ImGui::GetCurrentContext() != state.imgui_context)
        return;
    if (state.imgui_context) {
        CaptureImGuiSettings(state);
        UpdateMenuCursor(state, false);
    }
    if (state.win32_initialized) {
        ImGui_ImplWin32_Shutdown();
        state.win32_initialized = false;
    }
    if (state.imgui_context) {
        ImGui::DestroyContext(state.imgui_context);
        state.imgui_context = nullptr;
        state.prepared_fonts.reset();
    }
    state.completed_ui_frame = false;
    state.window = nullptr;
    state.selected_area = 0;
    state.render_api = EmbeddedRenderApi::None;
}
EmbeddedUiFrameResult DrawHostFrame(EmbeddedState &state, bool sampled,
                                    std::uint64_t capture_generation, bool probing) {
    // Lifecycle may be waiting for a queued Render task while it owns the
    // plugin gate. Both backends must pump the dispatcher before trying it.
    if (state.diagnostics.render_pump)
        static_cast<void>(state.diagnostics.render_pump());
    EmbeddedUiFrameResult result;
    if (!state.plugins || !state.imgui_context ||
        state.graphics_retirement_requested.load(std::memory_order_acquire))
        return result;
    PerformanceTimer ui_timer(state.performance, EmbeddedPerformanceStage::RenderUi, sampled);
    // Window input belongs to the host. A busy plugin must not swallow a
    // visibility change or leave its previous frame on screen.
    const auto settings = ReadPlatformSettings(state.diagnostics.settings_snapshot);
    if (settings && settings->ready) {
        state.settings_keys = {settings->values.input_menu_toggle, settings->values.input_hide_all_toggle};
    }
    const auto keys = state.CurrentMenuKeys();
    const auto hotkeys = ConsumeEmbeddedMenuHotkeys(
        state, keys.toggle, keys.hide_all, PlatformUiCapturingHotkey());
    bool visibility_changed = false;
    if (hotkeys.toggle_hide_all) {
        const bool hidden = HostUiAllHidden();
        SetHostUiAllHidden(!hidden);
        visibility_changed = hidden != HostUiAllHidden();
    }
    if (hotkeys.toggle_menu) {
        const bool expanding = HostUiMenusCollapsed();
        SetHostUiMenusCollapsed(!expanding);
        visibility_changed |= expanding != HostUiMenusCollapsed();
        if (expanding)
            static_cast<void>(RevealPlatformUi());
    }
    const bool expanded = ApplyHostUiManagementExpansionRequest();
    if (visibility_changed || expanded) {
        state.completed_ui_frame = false;
        if (state.menu_cursor_active && !HostUiMenusCaptureMouse())
            UpdateMenuCursor(state, false);
        if (state.policy.use_ime && state.input_installed)
            state.ime->RequestApply();
        ReportRenderEvent(state, "render.visibility", expanded ? "Management window requested" :
            hotkeys.toggle_menu ? "Menu toggled" : "All overlays toggled");
    }
    auto& io = ImGui::GetIO();
    // An invalidated backend cannot replay draw lists with its old texture.
    const bool recover = !io.Fonts->TexID && ImGui::GetFrameCount() > 0;
    if (recover) state.completed_ui_frame = false;
    PerformanceTimer gate_timer(state.performance, EmbeddedPerformanceStage::RenderPrepareLockWait, sampled);
    std::unique_lock frame_lock(*state.plugin_mutex, std::try_to_lock);
    gate_timer.Stop();
    if (!frame_lock.owns_lock())
        return result;
    // Preparing resources can retire the previous frame's atlas and textures.
    state.completed_ui_frame = false;
    if (state.policy.skip_hidden_ui && !probing && HostUiAllHidden() &&
        !state.plugins->HasHiddenRenderWork()) {
        state.imgui_frame_skipped.store(true, std::memory_order_release);
        if (state.menu_cursor_active)
            UpdateMenuCursor(state, false);
        result.input_published = PublishEmbeddedInputFrame(state);
        if (result.input_published)
            PublishEmbeddedUiCapture(state);
        result.skipped = true;
        frame_lock.unlock();
        NotifyRenderThread(state, capture_generation);
        return result;
    }
    // Invalidation clears the currently selected atlas ID even when the
    // backend released the host texture, not the plugin texture. Rebuild the
    // host before PrepareUiResources can retire or replace the selected atlas.
    const auto begin_backend = [&] {
        auto* const atlas = io.Fonts;
        const bool dx11 = state.render_api == EmbeddedRenderApi::D3D11;
        // Within a DX11 context a previously drawn frame already owns a
        // host view. A replacement device starts with a new ImGui context.
        if (!(dx11 && recover) && !atlas->TexID && !atlas->TexPixelsRGBA32) {
            if (!atlas->TexPixelsAlpha8 && !HostFontAtlas::RestorePixels(*atlas, dx11) && !atlas->Build())
                return false;
            if (!dx11 && !detail::PrepareFontPixels(*atlas)) return false;
        }
        state.backend->NewFrame(state);
        if (dx11 && !atlas->TexID) return false;
        if (atlas->TexID && (atlas->TexPixelsAlpha8 || atlas->TexPixelsRGBA32))
            ReleasePlatformUiFontAtlas(PlatformUiFontRetention::Rebuildable);
        return true;
    };
    if (recover) {
        auto* const combined = detail::PluginFontAtlas::From(io.Fonts);
        if (combined) {
            struct RestoreAtlas {
                ImGuiIO& io;
                ImFontAtlas* selected;
                ~RestoreAtlas() { io.Fonts = selected; }
            } restore{io, combined};
            io.Fonts = combined->host.get();
            io.Fonts->SetTexID(0);
            if (!begin_backend() || !io.Fonts->TexID) return result;
            combined->SetTexID(combined->texture);
        } else if (!begin_backend()) return result;
    }
    {
        PerformanceTimer timer(state.performance, EmbeddedPerformanceStage::RenderPrepareLocked,
                               sampled);
        SynchronizeHostFontScale(state);
        state.plugins->PrepareUiResources();
        PreparePlatformUiResources();
    }
    if (!recover && !begin_backend()) return result;
    {
        PerformanceTimer timer(state.performance, EmbeddedPerformanceStage::RenderFrameBegin,
                               sampled);
        if (state.imgui_frame_skipped.exchange(false)) {
            io.ClearEventsQueue();
            io.ClearInputKeys();
            io.ClearInputMouse();
        }
        UpdateMenuCursor(state, HostUiMenusCaptureMouse());
        ImGui_ImplWin32_NewFrame();
        if (state.policy.poll_imgui_input_every_frame || !state.input_installed)
            FeedPolledInput(state);
        ImGui::NewFrame();
        PrepareHostUiFrame();
    }
    const auto draw = [&] {
        {
            PerformanceTimer timer(state.performance, EmbeddedPerformanceStage::RenderInput,
                                   sampled);
            result.input_published = PublishEmbeddedInputFrame(state);
        }
        {
            PerformanceTimer timer(state.performance, EmbeddedPerformanceStage::RenderPlatformUi,
                                   sampled);
            DrawPlatformUi(settings);
        }
        const bool draw_plugins = !HostUiPluginDrawSuppressed();
        {
            PerformanceTimer timer(state.performance, EmbeddedPerformanceStage::RenderPluginDraw,
                                   sampled);
            if (draw_plugins)
                state.plugins->Draw(ImGui::GetCurrentContext(), HostUiAllHidden());
        }
        SyncPlatformPluginWindowRects(draw_plugins);
        if (result.input_published) {
            PerformanceTimer timer(state.performance, EmbeddedPerformanceStage::RenderCapture,
                                   sampled);
            PublishEmbeddedUiCapture(state);
        }
    };
    draw();
    frame_lock.unlock();
    PerformanceTimer finalize(state.performance, EmbeddedPerformanceStage::RenderFinalize, sampled);
    if (probing) {
        const auto p = ImGui::GetMainViewport()->Pos;
        auto *list = ImGui::GetForegroundDrawList();
        list->AddRectFilled({p.x + 2, p.y + 2}, {p.x + 30, p.y + 30}, IM_COL32(255, 0, 255, 255));
        list->AddRectFilled({p.x + 16, p.y + 2}, {p.x + 30, p.y + 30}, IM_COL32(0, 255, 255, 255));
    }
    if (!HostUiAllHidden() && state.overlay_frame)
        state.overlay_frame(ImGui::GetCurrentContext());
    ImGui::Render();
    if (ImGui::GetIO().WantSaveIniSettings)
        CaptureImGuiSettings(state);
    state.backend->PrepareDrawData(state, ImGui::GetDrawData());
    result.draw_data = ImGui::GetDrawData();
    result.completed = true;
    state.completed_ui_frame = true;
    NotifyRenderThread(state, capture_generation);
    return result;
}
} // namespace render
ABC_NAMESPACE_END
