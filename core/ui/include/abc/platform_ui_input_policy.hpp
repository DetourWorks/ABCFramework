#pragma once

#include <abc/brand_config.hpp>
#include <abc/ui_config.hpp>

ABC_NAMESPACE_BEGIN

// Window messages retain short taps between frames. A configured physical-edge
// policy also covers hosts whose window hooks suppress legacy key messages.
class PlatformMenuHotkey final {
public:
    void Configure(unsigned virtual_key, int asynchronous_key_state) noexcept {
        if (virtual_key_ == virtual_key) return;
        virtual_key_ = virtual_key;
        pending_toggle_ = false;
        down_ = (asynchronous_key_state & 0x8000) != 0;
    }

    void RecordKeyDown(unsigned virtual_key, bool repeated) noexcept {
        if (virtual_key != virtual_key_) return;
        if constexpr (ABC_UI_PHYSICAL_HOTKEY_EDGES != 0) {
            if (!repeated && !down_) pending_toggle_ = !pending_toggle_;
            down_ = true;
        } else {
            if (!repeated) pending_toggle_ = !pending_toggle_;
        }
    }

    void RecordKeyUp(unsigned virtual_key) noexcept {
        if (virtual_key == virtual_key_) down_ = false;
    }

    void Reset() noexcept { pending_toggle_ = false; }

    [[nodiscard]] bool Consume(
        bool recording_menu_key, bool focused, int asynchronous_key_state) noexcept {
        return Consume(recording_menu_key, focused, asynchronous_key_state, true);
    }

    [[nodiscard]] bool Consume(
        bool recording_menu_key, bool focused, int asynchronous_key_state,
        bool use_window_messages) noexcept {
        const bool down = (asynchronous_key_state & 0x8000) != 0;
        const bool pressed = ABC_UI_PHYSICAL_HOTKEY_EDGES != 0
            ? pending_toggle_ || (down && !down_)
            : use_window_messages ? pending_toggle_ : down && !down_;
        pending_toggle_ = false;
        // Sampling across focus and recording gates prevents a held control
        // from becoming a fresh press when either gate opens again.
        down_ = down;
        return !recording_menu_key && focused && pressed;
    }

private:
    unsigned virtual_key_{};
    bool pending_toggle_{};
    bool down_{};
};

// Retained for existing callers of the legacy polling helper.
[[nodiscard]] constexpr bool ShouldTogglePlatformMenus(
    bool recording_menu_key, int asynchronous_key_state) noexcept {
    return !recording_menu_key && (asynchronous_key_state & 1) != 0;
}

ABC_NAMESPACE_END
