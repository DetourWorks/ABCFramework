#include <abc/render/embedded_host.hpp>
#include <abc/render/embedded_ime.hpp>
#include <abc/render/embedded_input_policy.hpp>

#include <abc/host_ui_service.hpp>

#include <imgui.h>
#include <backends/imgui_impl_win32.h>

#include <imm.h>

#include <algorithm>
#include <iterator>
#include <limits>
#include <string>
#include <optional>

#if defined(_MSC_VER)
#pragma comment(lib, "imm32.lib")
#endif

extern IMGUI_IMPL_API LRESULT ImGui_ImplWin32_WndProcHandler(HWND window, UINT message,
                                                             WPARAM wparam, LPARAM lparam);

ABC_NAMESPACE_BEGIN
namespace render {
namespace {

// A resume can be posted before the HWND thread processes the suspension.
// Preserve the release in message order even if the renderer is Ready again.
constexpr WPARAM kSuspendInput = 1;

bool IsMouseMessage(UINT message) noexcept {
    return message >= WM_MOUSEFIRST && message <= WM_MOUSELAST;
}

bool IsKeyboardMessage(UINT message) noexcept {
    switch (message) {
    case WM_KEYDOWN:
    case WM_KEYUP:
    case WM_SYSKEYDOWN:
    case WM_SYSKEYUP:
        return true;
    default:
        return false;
    }
}

bool IsKeyboardReleaseMessage(UINT message) noexcept {
    return message == WM_KEYUP || message == WM_SYSKEYUP;
}

bool IsTextMessage(UINT message) noexcept {
    switch (message) {
    case WM_CHAR:
    case WM_SYSCHAR:
    case WM_DEADCHAR:
    case WM_SYSDEADCHAR:
    case WM_UNICHAR:
        return true;
    default:
        return false;
    }
}

bool IsClipboardMessage(UINT message) noexcept {
    switch (message) {
    case WM_PASTE:
    case WM_COPY:
    case WM_CUT:
    case WM_CLEAR:
        return true;
    default:
        return false;
    }
}

bool IsFocusMessage(UINT message) noexcept {
    return message == WM_SETFOCUS || message == WM_KILLFOCUS || message == WM_INPUTLANGCHANGE;
}

bool IsFocusLossMessage(UINT message, WPARAM wparam) noexcept {
    return message == WM_KILLFOCUS || message == WM_DESTROY || message == WM_NCDESTROY ||
           (message == WM_ACTIVATEAPP && wparam == FALSE);
}

void ClearInputMailbox(EmbeddedInputMailbox &mailbox, InputResetReason reason) noexcept {
    mailbox.menu_hotkey.Reset();
    mailbox.hide_all_hotkey.Reset();
    mailbox.frame = {};
    mailbox.pressed_since_drain.fill(false);
    mailbox.mouse_pressed_since_drain.fill(false);
    mailbox.last_foreground_focused.store(false, std::memory_order_release);
    mailbox.last_published_mouse_x = 0.0F;
    mailbox.last_published_mouse_y = 0.0F;
    mailbox.pending_wheel_delta = 0;
    mailbox.mouse_position_published = false;
    mailbox.last_foreground = false;
    mailbox.last_full_async_reconcile_ms = 0;
    mailbox.reset_pending = reason != InputResetReason::None;
    mailbox.reset_reason = reason;
}

void UpdateModifiers(InputFrameState &frame) noexcept {
    const bool shift = frame.keys[VK_SHIFT] || frame.keys[VK_LSHIFT] || frame.keys[VK_RSHIFT];
    const bool control =
        frame.keys[VK_CONTROL] || frame.keys[VK_LCONTROL] || frame.keys[VK_RCONTROL];
    const bool alt = frame.keys[VK_MENU] || frame.keys[VK_LMENU] || frame.keys[VK_RMENU];
    const bool super = frame.keys[VK_LWIN] || frame.keys[VK_RWIN];
    frame.modifiers = (shift ? ToMask(InputModifier::Shift) : 0U) |
                      (control ? ToMask(InputModifier::Control) : 0U) |
                      (alt ? ToMask(InputModifier::Alt) : 0U) |
                      (super ? ToMask(InputModifier::Super) : 0U);
}

UINT NormalizeModifierVirtualKey(UINT virtual_key, LPARAM lparam) noexcept {
    switch (virtual_key) {
    case VK_SHIFT: {
        const UINT scan_code = static_cast<UINT>((lparam >> 16U) & 0xffU);
        const UINT translated = MapVirtualKeyW(scan_code, MAPVK_VSC_TO_VK_EX);
        return translated == VK_LSHIFT || translated == VK_RSHIFT ? translated : virtual_key;
    }
    case VK_CONTROL:
        return (lparam & 0x01000000L) != 0 ? VK_RCONTROL : VK_LCONTROL;
    case VK_MENU:
        return (lparam & 0x01000000L) != 0 ? VK_RMENU : VK_LMENU;
    default:
        return virtual_key;
    }
}

void RecordKeyboardMessage(EmbeddedInputMailbox &mailbox, UINT message, WPARAM wparam,
                           LPARAM lparam) noexcept {
    if (!IsKeyboardMessage(message) || wparam == 0 || wparam >= kInputKeyCount) {
        return;
    }
    const bool down = !IsKeyboardReleaseMessage(message);
    const UINT virtual_key = static_cast<UINT>(wparam);
    const UINT normalized = NormalizeModifierVirtualKey(virtual_key, lparam);
    if (down) {
        mailbox.menu_hotkey.RecordKeyDown(normalized, (lparam & 0x40000000L) != 0);
        mailbox.hide_all_hotkey.RecordKeyDown(normalized, (lparam & 0x40000000L) != 0);
    }
    mailbox.frame.keys[virtual_key] = down;
    if (down)
        mailbox.pressed_since_drain[virtual_key] = true;
    else {
        mailbox.menu_hotkey.RecordKeyUp(normalized);
        mailbox.hide_all_hotkey.RecordKeyUp(normalized);
    }
    if (normalized < kInputKeyCount) {
        mailbox.frame.keys[normalized] = down;
        if (down)
            mailbox.pressed_since_drain[normalized] = true;
    }
    UpdateModifiers(mailbox.frame);
}

int MouseButtonForMessage(UINT message, WPARAM wparam) noexcept {
    switch (message) {
    case WM_LBUTTONDOWN:
    case WM_LBUTTONDBLCLK:
    case WM_LBUTTONUP:
        return 0;
    case WM_RBUTTONDOWN:
    case WM_RBUTTONDBLCLK:
    case WM_RBUTTONUP:
        return 1;
    case WM_MBUTTONDOWN:
    case WM_MBUTTONDBLCLK:
    case WM_MBUTTONUP:
        return 2;
    case WM_XBUTTONDOWN:
    case WM_XBUTTONDBLCLK:
    case WM_XBUTTONUP:
        return GET_XBUTTON_WPARAM(wparam) == XBUTTON1 ? 3 : 4;
    default:
        return -1;
    }
}

bool IsMouseButtonRelease(UINT message) noexcept {
    return message == WM_LBUTTONUP || message == WM_RBUTTONUP || message == WM_MBUTTONUP ||
           message == WM_XBUTTONUP;
}

void RecordMouseMessage(EmbeddedInputMailbox &mailbox, UINT message, WPARAM wparam,
                        LPARAM lparam) noexcept {
    const int button = MouseButtonForMessage(message, wparam);
    if (message == WM_MOUSEMOVE || button >= 0) {
        mailbox.frame.mouse_x = static_cast<float>(static_cast<short>(LOWORD(lparam)));
        mailbox.frame.mouse_y = static_cast<float>(static_cast<short>(HIWORD(lparam)));
    }
    if (button >= 0 && static_cast<std::size_t>(button) < mailbox.frame.mouse_buttons.size()) {
        mailbox.frame.mouse_buttons[static_cast<std::size_t>(button)] =
            !IsMouseButtonRelease(message);
        if (!IsMouseButtonRelease(message))
            mailbox.mouse_pressed_since_drain[static_cast<std::size_t>(button)] = true;
    }
    if (message == WM_MOUSEWHEEL) {
        const std::int64_t delta = static_cast<std::int64_t>(GET_WHEEL_DELTA_WPARAM(wparam));
        const std::int64_t lower = (std::numeric_limits<std::int32_t>::min)();
        const std::int64_t upper = (std::numeric_limits<std::int32_t>::max)();
        mailbox.pending_wheel_delta =
            (std::clamp)(mailbox.pending_wheel_delta + delta, lower, upper);
    }
}

bool IsAssignedVirtualKey(std::size_t key) noexcept {
    // Skip unassigned / reserved virtual-key ranges so we don't burn kernel calls on dead slots.
    if (key == 0 || key == 0x07 || key == 0x0A || key == 0x0B || key == 0x0E || key == 0x0F ||
        key == 0x16 || key == 0x1A || (key >= 0x3A && key <= 0x40) ||
        (key >= 0x88 && key <= 0x8F) || (key >= 0x97 && key <= 0x9F) ||
        (key >= 0xB8 && key <= 0xB9) || (key >= 0xC1 && key <= 0xDA) || key == 0xE0 ||
        key == 0xE8) {
        return false;
    }
    return true;
}

struct AsyncInputPoll final {
    bool foreground{};
    bool full_scan{};
    bool cursor_valid{};
    float mouse_x{};
    float mouse_y{};
    std::array<bool, kInputKeyCount> keys{};
    std::array<bool, kInputMouseButtonCount> mouse_buttons{};
};

constexpr UINT kAlwaysPolledModifierKeys[]{
    VK_SHIFT, VK_CONTROL, VK_MENU,    VK_LSHIFT,  VK_RSHIFT,  VK_LCONTROL, VK_RCONTROL,
    VK_LMENU, VK_RMENU,   VK_LBUTTON, VK_RBUTTON, VK_MBUTTON, VK_XBUTTON1, VK_XBUTTON2};

AsyncInputPoll PollAsyncInputUnlocked(
    HWND window, bool do_full_scan,
    const std::array<bool, kInputKeyCount> &currently_down) noexcept {
    AsyncInputPoll polled;
    polled.foreground = window != nullptr && GetForegroundWindow() == window;
    if (!polled.foreground) {
        return polled;
    }
    polled.full_scan = do_full_scan;
    if (do_full_scan) {
        for (std::size_t key = 1; key < polled.keys.size(); ++key) {
            if (!IsAssignedVirtualKey(key))
                continue;
            polled.keys[key] = (GetAsyncKeyState(static_cast<int>(key)) & 0x8000) != 0;
        }
    } else {
        // WndProc delivers real-time WM_KEYDOWN/WM_KEYUP transitions. On normal
        // frames, only reconcile currently held keys (preventing stuck keys),
        // L/R modifiers, and mouse buttons (~14 calls instead of ~175).
        polled.keys = currently_down;
        for (std::size_t key = 1; key < polled.keys.size(); ++key) {
            if (!polled.keys[key])
                continue;
            polled.keys[key] = (GetAsyncKeyState(static_cast<int>(key)) & 0x8000) != 0;
        }
        for (const UINT vk : kAlwaysPolledModifierKeys) {
            polled.keys[vk] = (GetAsyncKeyState(static_cast<int>(vk)) & 0x8000) != 0;
        }
    }
    // Reuse the mouse virtual keys already sampled above (saves 5 kernel calls/frame).
    polled.mouse_buttons[0] = polled.keys[VK_LBUTTON];
    polled.mouse_buttons[1] = polled.keys[VK_RBUTTON];
    polled.mouse_buttons[2] = polled.keys[VK_MBUTTON];
    polled.mouse_buttons[3] = polled.keys[VK_XBUTTON1];
    polled.mouse_buttons[4] = polled.keys[VK_XBUTTON2];
    POINT cursor{};
    if (GetCursorPos(&cursor) && ScreenToClient(window, &cursor)) {
        polled.cursor_valid = true;
        polled.mouse_x = static_cast<float>(cursor.x);
        polled.mouse_y = static_cast<float>(cursor.y);
    }
    return polled;
}

struct PolledAsyncInput final {
    bool foreground{};
    bool full_poll{};
    bool has_cursor{};
    float mouse_x{};
    float mouse_y{};
    InputPollingInterest interest;
    std::array<bool, kInputKeyCount> sampled_keys{};
    std::array<bool, 5> sampled_mouse_buttons{};
    std::array<bool, kInputKeyCount> keys{};
    std::array<bool, 5> mouse_buttons{};
};

PolledAsyncInput SampleAsyncInputOutsideLock(
    const EmbeddedState &state, const bool was_foreground,
    const std::array<bool, kInputKeyCount> &held_keys,
    const std::array<bool, 5> &held_mouse_buttons) noexcept {
    PolledAsyncInput polled;
    polled.foreground = state.window != nullptr && GetForegroundWindow() == state.window;
    if (!polled.foreground)
        return polled;

    if (state.plugins != nullptr) {
        try {
            polled.interest = state.plugins->Input().PollingInterest();
        } catch (...) {
        }
    }
    polled.full_poll = !was_foreground || polled.interest.full_key_snapshot;

    constexpr UINT mouse_virtual_keys[]{VK_LBUTTON, VK_RBUTTON, VK_MBUTTON, VK_XBUTTON1,
                                        VK_XBUTTON2};
    if (polled.full_poll) {
        for (std::size_t key = 1; key < polled.keys.size(); ++key) {
            polled.keys[key] = (GetAsyncKeyState(static_cast<int>(key)) & 0x8000) != 0;
        }
        for (std::size_t index{}; index < std::size(mouse_virtual_keys); ++index) {
            polled.mouse_buttons[index] =
                (GetAsyncKeyState(static_cast<int>(mouse_virtual_keys[index])) & 0x8000) != 0;
        }
    } else {
        for (std::size_t key = 1; key < polled.keys.size(); ++key) {
            if (!polled.interest.watched_keys[key] && !held_keys[key])
                continue;
            polled.sampled_keys[key] = true;
            polled.keys[key] = (GetAsyncKeyState(static_cast<int>(key)) & 0x8000) != 0;
        }
        for (std::size_t index{}; index < std::size(mouse_virtual_keys); ++index) {
            if (!polled.interest.watched_mouse_buttons[index] && !held_mouse_buttons[index]) {
                continue;
            }
            polled.sampled_mouse_buttons[index] = true;
            polled.mouse_buttons[index] =
                (GetAsyncKeyState(static_cast<int>(mouse_virtual_keys[index])) & 0x8000) != 0;
        }
    }

    POINT cursor{};
    if (state.window != nullptr && GetCursorPos(&cursor) && ScreenToClient(state.window, &cursor)) {
        polled.has_cursor = true;
        polled.mouse_x = static_cast<float>(cursor.x);
        polled.mouse_y = static_cast<float>(cursor.y);
    }
    return polled;
}

void ApplyPolledAsyncInputLocked(const PolledAsyncInput &polled,
                                 EmbeddedInputMailbox &mailbox) noexcept {
    mailbox.last_foreground_focused.store(polled.foreground, std::memory_order_release);
    mailbox.frame.window_focused = polled.foreground;
    if (!polled.foreground) {
        mailbox.frame.keys.fill(false);
        mailbox.frame.mouse_buttons.fill(false);
        mailbox.pressed_since_drain.fill(false);
        mailbox.mouse_pressed_since_drain.fill(false);
        UpdateModifiers(mailbox.frame);
        return;
    }
    for (std::size_t key = 1; key < mailbox.frame.keys.size(); ++key) {
        if ((polled.full_poll || polled.sampled_keys[key]) && !mailbox.pressed_since_drain[key]) {
            mailbox.frame.keys[key] = polled.keys[key];
        }
    }
    for (std::size_t index{}; index < polled.mouse_buttons.size(); ++index) {
        if ((polled.full_poll || polled.sampled_mouse_buttons[index]) &&
            !mailbox.mouse_pressed_since_drain[index]) {
            mailbox.frame.mouse_buttons[index] = polled.mouse_buttons[index];
        }
    }
    mailbox.pressed_since_drain.fill(false);
    mailbox.mouse_pressed_since_drain.fill(false);
    if (polled.has_cursor) {
        mailbox.frame.mouse_x = polled.mouse_x;
        mailbox.frame.mouse_y = polled.mouse_y;
    }
    UpdateModifiers(mailbox.frame);
}

struct DrainedInputFrame final {
    InputFrameState frame;
    InputResetReason reset_reason{InputResetReason::None};
};

DrainedInputFrame DrainInputFrame(EmbeddedState &state) noexcept {
    EmbeddedInputMailbox &mailbox = state.input_mailbox;
    const ULONGLONG now_ms = GetTickCount64();
    std::array<bool, kInputKeyCount> prior_down{};
    bool need_full_scan = !state.input_installed;
    {
        std::scoped_lock lock(mailbox.mutex);
        if (mailbox.reset_pending) {
            const InputResetReason reason = mailbox.reset_reason;
            mailbox.reset_pending = false;
            mailbox.reset_reason = InputResetReason::None;
            return {{}, reason};
        }
        if (!need_full_scan) {
            need_full_scan = !mailbox.last_foreground ||
                             mailbox.last_full_async_reconcile_ms == 0 ||
                             (now_ms - mailbox.last_full_async_reconcile_ms >= 100ULL);
        }
        if (!need_full_scan) {
            prior_down = mailbox.frame.keys;
        }
    }

    // Poll Win32 physical state outside input_mailbox.mutex so WndProc is never stalled.
    const AsyncInputPoll polled =
        state.policy.polling_interest_input
            ? AsyncInputPoll{}
            : PollAsyncInputUnlocked(state.window, need_full_scan, prior_down);
    std::array<bool, 5> held_mouse{};
    bool was_focused{};
    {
        std::scoped_lock lock(mailbox.mutex);
        if (state.policy.polling_interest_input) {
            std::copy_n(mailbox.frame.mouse_buttons.begin(), held_mouse.size(), held_mouse.begin());
            prior_down = mailbox.frame.keys;
            was_focused = mailbox.last_foreground_focused.load(std::memory_order_acquire);
        }
    }
    const PolledAsyncInput interested =
        state.policy.polling_interest_input
            ? SampleAsyncInputOutsideLock(state, was_focused, prior_down, held_mouse)
            : PolledAsyncInput{};

    std::scoped_lock lock(mailbox.mutex);
    if (mailbox.reset_pending) {
        const InputResetReason reason = mailbox.reset_reason;
        mailbox.reset_pending = false;
        mailbox.reset_reason = InputResetReason::None;
        return {{}, reason};
    }

    if (!state.policy.polling_interest_input) {
        mailbox.last_foreground = polled.foreground;
        mailbox.frame.window_focused = polled.foreground;
        if (!polled.foreground) {
            mailbox.frame.keys.fill(false);
            mailbox.frame.mouse_buttons.fill(false);
            mailbox.last_full_async_reconcile_ms = 0;
        } else {
            if (polled.full_scan) {
                mailbox.frame.keys = polled.keys;
                mailbox.last_full_async_reconcile_ms = now_ms;
            } else {
                // Preserve any new WM_KEYDOWN delivered by WndProc while we polled unlocked,
                // while applying verified releases & modifier/mouse states.
                for (std::size_t key = 1; key < mailbox.frame.keys.size(); ++key) {
                    if (prior_down[key] && !polled.keys[key]) {
                        mailbox.frame.keys[key] = false;
                    }
                }
                for (const UINT vk : kAlwaysPolledModifierKeys) {
                    mailbox.frame.keys[vk] = polled.keys[vk];
                }
            }
            mailbox.frame.mouse_buttons = polled.mouse_buttons;
            if (polled.cursor_valid) {
                mailbox.frame.mouse_x = polled.mouse_x;
                mailbox.frame.mouse_y = polled.mouse_y;
            }
        }
    } else {
        ApplyPolledAsyncInputLocked(interested, mailbox);
    }
    UpdateModifiers(mailbox.frame);
    InputFrameState frame = mailbox.frame;
    frame.timestamp_milliseconds = static_cast<std::uint64_t>(now_ms);
    if (!state.policy.polling_interest_input) {
        mailbox.pressed_since_drain.fill(false);
        mailbox.mouse_pressed_since_drain.fill(false);
    }
    if (mailbox.mouse_position_published) {
        frame.mouse_delta_x = frame.mouse_x - mailbox.last_published_mouse_x;
        frame.mouse_delta_y = frame.mouse_y - mailbox.last_published_mouse_y;
    } else {
        frame.mouse_delta_x = 0.0F;
        frame.mouse_delta_y = 0.0F;
        mailbox.mouse_position_published = true;
    }
    mailbox.last_published_mouse_x = frame.mouse_x;
    mailbox.last_published_mouse_y = frame.mouse_y;
    frame.mouse_wheel_delta = static_cast<std::int32_t>(mailbox.pending_wheel_delta);
    mailbox.pending_wheel_delta = 0;
    frame.keys[0] = false;
    return {frame, InputResetReason::None};
}

InputUiCaptureState CurrentUiCapture() noexcept {
    InputUiCaptureState capture;
    if (ImGui::GetCurrentContext() == nullptr || !HostUiMenusCaptureMouse()) {
        return capture;
    }
    const ImGuiIO &io = ImGui::GetIO();
    capture.flags = ToFlags(InputCaptureFlag::Mouse);
    if (io.WantCaptureKeyboard) {
        capture.flags |= ToFlags(InputCaptureFlag::Keyboard);
    }
    if (io.WantTextInput || io.WantCaptureKeyboard) {
        capture.flags |= ToFlags(InputCaptureFlag::Text);
    }
    // This runs both immediately after NewFrame and after every plugin has
    // closed its windows. Use global queries so capture is valid without a
    // current ImGui window on either boundary.
    capture.item_hovered = ImGui::IsAnyItemHovered();
    capture.window_focused = ImGui::IsWindowFocused(ImGuiFocusedFlags_AnyWindow);
    capture.item_active = ImGui::IsAnyItemActive();
    return capture;
}

void SetEmbeddedImeData(ImGuiContext *, ImGuiViewport *viewport, ImGuiPlatformImeData *data) {
    auto *state = g_state.load(std::memory_order_acquire);
    if (state == nullptr || !state->policy.use_ime || viewport->PlatformHandleRaw != state->window)
        return;
    const POINT position{static_cast<LONG>(data->InputPos.x - viewport->Pos.x),
                         static_cast<LONG>(data->InputPos.y - viewport->Pos.y)};
    state->ime->Request(data->WantVisible, position);
}

void QueueClipboardText(ImGuiIO &io) noexcept {
    try {
        const char *text = ImGui::GetClipboardText();
        if (text != nullptr && *text != '\0')
            io.AddInputCharactersUTF8(text);
    } catch (...) {
        // Clipboard providers are outside the renderer's failure boundary.
    }
}

void QueueUnicodeCharacter(WPARAM wparam, ImGuiIO &io) noexcept {
    if (wparam == UNICODE_NOCHAR || wparam == 0 || wparam > 0x10ffff)
        return;
    try {
        io.AddInputCharacter(static_cast<unsigned int>(wparam));
    } catch (...) {
        // A rejected character is preferable to unwinding through WndProc.
    }
}

bool IsImeMessage(UINT message) noexcept {
    switch (message) {
    case WM_IME_SETCONTEXT:
    case WM_IME_NOTIFY:
    case WM_IME_CONTROL:
    case WM_IME_COMPOSITIONFULL:
    case WM_IME_SELECT:
    case WM_IME_CHAR:
    case WM_IME_REQUEST:
    case WM_IME_STARTCOMPOSITION:
    case WM_IME_ENDCOMPOSITION:
    case WM_IME_COMPOSITION:
        return true;
    default:
        return false;
    }
}

bool IsImeTextMessage(UINT message) noexcept {
    return message == WM_IME_CHAR || message == WM_IME_COMPOSITION;
}

void QueueImeResult(HWND window, LPARAM lparam, ImGuiIO &io) noexcept {
    try {
        if ((static_cast<std::uintptr_t>(lparam) & GCS_RESULTSTR) == 0)
            return;

        std::wstring utf16;
        {
            HIMC context = ImmGetContext(window);
            if (context == nullptr)
                return;
            struct ContextLease final {
                HWND window;
                HIMC context;
                ~ContextLease() { ImmReleaseContext(window, context); }
            } lease{window, context};
            const LONG byte_count = ImmGetCompositionStringW(context, GCS_RESULTSTR, nullptr, 0);
            if (byte_count <= 0 || byte_count > 64 * 1024 ||
                (byte_count % static_cast<LONG>(sizeof(wchar_t))) != 0) {
                return;
            }

            utf16.assign(static_cast<std::size_t>(byte_count) / sizeof(wchar_t), L'\0');
            const LONG copied =
                ImmGetCompositionStringW(context, GCS_RESULTSTR, utf16.data(), byte_count);
            if (copied != byte_count || utf16.empty())
                return;
        }

        const int utf8_size = WideCharToMultiByte(
            CP_UTF8, 0, utf16.data(), static_cast<int>(utf16.size()), nullptr, 0, nullptr, nullptr);
        if (utf8_size <= 0)
            return;
        std::string utf8(static_cast<std::size_t>(utf8_size), '\0');
        if (WideCharToMultiByte(CP_UTF8, 0, utf16.data(), static_cast<int>(utf16.size()),
                                utf8.data(), utf8_size, nullptr, nullptr) == utf8_size) {
            io.AddInputCharactersUTF8(utf8.c_str());
        }
    } catch (...) {
        // Input delivery must never turn an allocation failure into a host crash.
    }
}

void QueueImeCharacter(WPARAM wparam, ImGuiIO &io) noexcept {
    if (wparam == UNICODE_NOCHAR || wparam == 0 || wparam > 0xffff)
        return;
    try {
        io.AddInputCharacterUTF16(static_cast<ImWchar16>(wparam));
    } catch (...) {
        // A rejected IME code unit is preferable to unwinding through WndProc.
    }
}

std::optional<DWORD> RawInputType(LPARAM lparam) noexcept {
    RAWINPUTHEADER header{};
    UINT size = sizeof(header);
    if (GetRawInputData(reinterpret_cast<HRAWINPUT>(lparam), RID_HEADER, &header, &size,
                        sizeof(RAWINPUTHEADER)) != sizeof(header)) {
        return std::nullopt;
    }
    return header.dwType;
}

bool IsRawMouseInput(LPARAM lparam) noexcept {
    RAWINPUTHEADER header{};
    UINT size = sizeof(header);
    return GetRawInputData(reinterpret_cast<HRAWINPUT>(lparam), RID_HEADER, &header, &size,
                           sizeof(RAWINPUTHEADER)) == sizeof(header) &&
           header.dwType == RIM_TYPEMOUSE;
}

LRESULT ForwardToGameWindowProc(EmbeddedState *state, HWND window, UINT message, WPARAM wparam,
                                LPARAM lparam) noexcept {
    return state != nullptr && state->original_window_proc != nullptr
               ? CallWindowProcW(state->original_window_proc, window, message, wparam, lparam)
               : DefWindowProcW(window, message, wparam, lparam);
}

void ClearConsumedGameKeys(EmbeddedState& state) noexcept {
    for (auto& key : state.consumed_game_keys) key.store(false, std::memory_order_relaxed);
}

LRESULT CALLBACK EmbeddedWindowProc(HWND window, UINT message, WPARAM wparam, LPARAM lparam) {
    auto *state = g_state.load(std::memory_order_acquire);
    const bool host_window = state != nullptr && window == state->window;
    const bool focus_lost = host_window && IsFocusLossMessage(message, wparam);
    if (focus_lost) ClearConsumedGameKeys(*state);
    if (host_window && state->policy.use_ime) {
        // Restoration also runs while Render is stopping, before this subclass
        // and the ImGui context are released.
        if (state->ime->Message() != 0 && message == state->ime->Message()) {
            const bool ready =
                wparam != kSuspendInput && state->renderer.load() == RendererLifecycle::Ready;
            return state->ime->Apply(ready && HostUiMenusCaptureMouse()) ? TRUE : FALSE;
        }
        if (focus_lost) {
            state->ime->Reset(false);
        } else if (message == WM_SETFOCUS)
            state->ime->RequestApply();
    }
    if (state != nullptr)
        RecordEmbeddedInputMessage(*state, message, wparam, lparam);
    if (state != nullptr && state->renderer.load() == RendererLifecycle::Ready &&
        !state->imgui_frame_skipped.load(std::memory_order_acquire) &&
        ImGui::GetCurrentContext() != nullptr) {
        // A locked window remains visible while menus are collapsed, but it
        // never owns input. The menu gate therefore precedes all ImGui flags.
        const bool menus_expanded = HostUiMenusCaptureMouse();
        if (!menus_expanded && state->policy.use_ime)
            state->ime->Reset();
        const ImGuiIO &io = ImGui::GetIO();
        const bool capture_mouse = HostUiMenusCaptureMouse();
        const bool capture_keyboard = menus_expanded && io.WantCaptureKeyboard;
        // WantTextInput is the explicit desktop/mobile text-input signal. On
        // desktop ImGui versions it is commonly false for InputText, while
        // WantCaptureKeyboard is true, so accept either signal for text.
        const bool capture_text = menus_expanded && (io.WantTextInput || io.WantCaptureKeyboard);
        const bool mouse_message = IsMouseMessage(message);
        const bool raw_mouse = message == WM_INPUT && IsRawMouseInput(lparam);
        const auto raw_type = message == WM_INPUT ? RawInputType(lparam) : std::nullopt;
        const bool raw_keyboard =
            !state->policy.use_ime && raw_type == static_cast<DWORD>(RIM_TYPEKEYBOARD);
        const bool ime_message = !state->policy.use_ime && IsImeMessage(message);
        const bool keyboard_message = IsKeyboardMessage(message);
        const bool text_message = IsTextMessage(message);
        const bool clipboard_message = IsClipboardMessage(message);
        const bool focus_message = IsFocusMessage(message);
        bool consume_game_key{};
        if (keyboard_message && wparam > 0 && wparam < kInputKeyCount) {
            const auto key = static_cast<InputKey>(wparam);
            consume_game_key = state->consumed_game_keys[key].load(std::memory_order_relaxed);
            if (!IsKeyboardReleaseMessage(message) && (lparam & (LPARAM{1} << 30)) == 0 &&
                menus_expanded && state->plugins) {
                InputModifierMask modifiers{};
                {
                    std::scoped_lock lock(state->input_mailbox.mutex);
                    modifiers = state->input_mailbox.frame.modifiers;
                }
                InputUiCaptureState capture;
                if (capture_mouse)
                    capture.flags |= ToFlags(InputCaptureFlag::Mouse);
                if (capture_keyboard)
                    capture.flags |= ToFlags(InputCaptureFlag::Keyboard);
                if (capture_text)
                    capture.flags |= ToFlags(InputCaptureFlag::Text);
                consume_game_key =
                    consume_game_key || state->plugins->ConsumesGameKey(key, modifiers, capture);
            }
            state->consumed_game_keys[key].store(
                consume_game_key && !IsKeyboardReleaseMessage(message), std::memory_order_relaxed);
        }

        if (ShouldForwardCollapsedClientCursorToGame(capture_mouse, message,
                                                     static_cast<std::uint16_t>(LOWORD(lparam)))) {
            return ForwardToGameWindowProc(state, window, message, wparam, lparam);
        }

        if (capture_mouse && (mouse_message || raw_mouse)) {
            static_cast<void>(ImGui_ImplWin32_WndProcHandler(window, message, wparam, lparam));
        }
        if (capture_mouse && mouse_message) {
            return TRUE;
        }
        if ((capture_mouse && raw_mouse) || (capture_keyboard && raw_keyboard)) {
            // DefWindowProc performs the required WM_INPUT cleanup after the
            // backend has observed the packet. Do not leave raw input queued.
            return DefWindowProcW(window, message, wparam, lparam);
        }

        // Keep ImGui's key state coherent across a menu transition. Release
        // messages are forwarded without ever being consumed by the game.
        const bool forward_keyboard =
            keyboard_message && (consume_game_key || (menus_expanded && capture_keyboard) ||
                                 IsKeyboardReleaseMessage(message));
        const bool forward_text = text_message && capture_text;
        const bool forward_clipboard = clipboard_message && capture_text;
        const bool forward_ime = ime_message && menus_expanded;
        if (forward_keyboard || forward_text || forward_clipboard || forward_ime || focus_message) {
            static_cast<void>(ImGui_ImplWin32_WndProcHandler(window, message, wparam, lparam));
            if (forward_ime && capture_text && message == WM_IME_COMPOSITION)
                QueueImeResult(window, lparam, ImGui::GetIO());
            if (forward_ime && capture_text && message == WM_IME_CHAR)
                QueueImeCharacter(wparam, ImGui::GetIO());
            if (forward_text && message == WM_UNICHAR) {
                QueueUnicodeCharacter(wparam, ImGui::GetIO());
            }
            if (forward_clipboard && message == WM_PASTE)
                QueueClipboardText(ImGui::GetIO());
        }

        LRESULT ime_result{};
        if (state->policy.use_ime && state->ime->HandleMessage(message, wparam, lparam, ime_result))
            return ime_result;
        if ((capture_keyboard || consume_game_key) && keyboard_message)
            return TRUE;
        if (capture_text &&
            (text_message || clipboard_message || (ime_message && IsImeTextMessage(message)))) {
            return TRUE;
        }
    }
    return ForwardToGameWindowProc(state, window, message, wparam, lparam);
}

} // namespace

void SuspendEmbeddedInput(EmbeddedState &state) {
    ClearConsumedGameKeys(state);
    // No input frames are published while suspended. Reset the service now
    // and force a physical key scan on the first frame back.
    {
        std::scoped_lock lock(state.input_mailbox.mutex);
        ClearInputMailbox(state.input_mailbox, InputResetReason::None);
    }
    if (state.input_installed && state.policy.use_ime)
        PostMessageW(state.window, state.ime->Message(), kSuspendInput, 0);
    if (state.plugins)
        state.plugins->ResetInput(InputResetReason::Explicit);
}

void RecordEmbeddedInputMessage(EmbeddedState &state, UINT message, WPARAM wparam,
                                LPARAM lparam) noexcept {
    const bool focus_loss = IsFocusLossMessage(message, wparam);
    if (!focus_loss && !IsKeyboardMessage(message) && !IsMouseMessage(message)) {
        return;
    }
    try {
        EmbeddedInputMailbox &mailbox = state.input_mailbox;
        std::scoped_lock lock(mailbox.mutex);
        if (state.renderer.load() != RendererLifecycle::Ready)
            return;
        if (focus_loss) {
            ClearInputMailbox(mailbox, InputResetReason::FocusLost);
            return;
        }
        RecordKeyboardMessage(mailbox, message, wparam, lparam);
        RecordMouseMessage(mailbox, message, wparam, lparam);
    } catch (...) {
        // WndProc must not allow synchronization failures to unwind into the
        // game. A subsequent Render frame will reconcile physical input.
    }
}

EmbeddedMenuHotkeyActions ConsumeEmbeddedMenuHotkeys(EmbeddedState &state, unsigned menu_key,
                                                     unsigned hide_all_key,
                                                     bool recording_menu_key) {
    const int polled_menu = state.policy.polling_interest_input && menu_key
                                ? GetAsyncKeyState(static_cast<int>(menu_key))
                                : 0;
    const int polled_hide =
        state.policy.polling_interest_input && hide_all_key
            ? (menu_key == hide_all_key ? polled_menu
                                        : GetAsyncKeyState(static_cast<int>(hide_all_key)))
            : 0;
    std::scoped_lock lock(state.input_mailbox.mutex);
    const bool focused = state.window != nullptr && GetForegroundWindow() == state.window;
    const auto consume = [&](PlatformMenuHotkey &hotkey, unsigned key) {
        const int key_state =
            state.policy.polling_interest_input
                ? (key == menu_key ? polled_menu : polled_hide)
                : (state.input_installed ? 0 : GetAsyncKeyState(static_cast<int>(key)));
        hotkey.Configure(key, key_state);
        return state.policy.polling_interest_input
                   ? hotkey.Consume(recording_menu_key, focused, key_state)
                   : hotkey.Consume(recording_menu_key, focused, key_state, state.input_installed);
    };
    const bool toggle_menu = consume(state.input_mailbox.menu_hotkey, menu_key);
    const bool toggle_hide_all = consume(state.input_mailbox.hide_all_hotkey, hide_all_key);
    // A manually edited conflicting INI must not make one key run both actions.
    return {toggle_menu, toggle_hide_all && menu_key != hide_all_key};
}

bool PublishEmbeddedInputFrame(EmbeddedState &state) noexcept {
    if (state.plugins == nullptr)
        return false;
    try {
        const DrainedInputFrame drained = DrainInputFrame(state);
        if (drained.reset_reason != InputResetReason::None) {
            state.plugins->ResetInput(drained.reset_reason);
            return false;
        }
        state.plugins->PublishInputFrame(drained.frame, CurrentUiCapture());
        return true;
    } catch (...) {
        try {
            std::scoped_lock lock(state.input_mailbox.mutex);
            ClearInputMailbox(state.input_mailbox, InputResetReason::Explicit);
        } catch (...) {
        }
        return false;
    }
}

void PublishEmbeddedUiCapture(EmbeddedState &state) noexcept {
    if (state.plugins == nullptr)
        return;
    try {
        state.plugins->PublishUiCapture(CurrentUiCapture());
    } catch (...) {
        // Capture is advisory frame-local state. The next input ingress will
        // replace it, so renderer progress is more important than retrying.
    }
}

bool InstallEmbeddedInput(EmbeddedState &state) noexcept {
    state.input_installed = false;
    state.input_install_error = ERROR_SUCCESS;
    if (state.window == nullptr || !IsWindow(state.window)) {
        state.input_install_error = ERROR_INVALID_WINDOW_HANDLE;
        return false;
    }
    if (state.policy.use_ime && !state.ime->Initialize(state.window, state.identity.ime_message)) {
        state.input_install_error = GetLastError();
        return false;
    }
    SetLastError(ERROR_SUCCESS);
    const LONG_PTR previous = SetWindowLongPtrW(state.window, GWLP_WNDPROC,
                                                reinterpret_cast<LONG_PTR>(EmbeddedWindowProc));
    if (previous == 0) {
        const DWORD error = GetLastError();
        state.input_install_error = error == ERROR_SUCCESS ? ERROR_NOT_SUPPORTED : error;
        if (error != ERROR_SUCCESS) {
            // The exchange was refused, so the game still owns its procedure and
            // there is nothing to undo.
            return false;
        }
        // The exchange went through but produced no forwarding target. Leaving
        // this procedure installed would route every game message to
        // DefWindowProc and the window would stop responding, so put the
        // window back the only way still available and report the failure.
        if (GetWindowLongPtrW(state.window, GWLP_WNDPROC) ==
            reinterpret_cast<LONG_PTR>(EmbeddedWindowProc)) {
            SetLastError(ERROR_SUCCESS);
            static_cast<void>(SetWindowLongPtrW(state.window, GWLP_WNDPROC, previous));
        }
        return false;
    }
    state.original_window_proc = reinterpret_cast<WNDPROC>(previous);
    state.input_installed = true;
    if (state.policy.use_ime)
        ImGui::GetPlatformIO().Platform_SetImeDataFn = SetEmbeddedImeData;
    return true;
}

bool RestoreEmbeddedInput(EmbeddedState &state) noexcept {
    ClearConsumedGameKeys(state);
    try {
        std::scoped_lock lock(state.input_mailbox.mutex);
        ClearInputMailbox(state.input_mailbox, InputResetReason::FocusLost);
    } catch (...) {
    }
    if (state.original_window_proc == nullptr || !IsWindow(state.window)) {
        state.original_window_proc = nullptr;
        state.input_installed = false;
        return true;
    }
    if (state.policy.use_ime && !state.ime->Release())
        return false;
    state.input_installed = false;
    const auto current = reinterpret_cast<WNDPROC>(GetWindowLongPtrW(state.window, GWLP_WNDPROC));
    if (current == EmbeddedWindowProc) {
        SetWindowLongPtrW(state.window, GWLP_WNDPROC,
                          reinterpret_cast<LONG_PTR>(state.original_window_proc));
    }
    state.original_window_proc = nullptr;
    return true;
}

} // namespace render
ABC_NAMESPACE_END
