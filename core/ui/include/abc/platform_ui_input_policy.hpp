#pragma once

#include <abc/brand_config.hpp>

ABC_NAMESPACE_BEGIN

// Messages retain short taps. Physical edges cover missing messages, and the
// shared down state prevents a late key-down from repeating an observed press.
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
        if (!repeated && !down_) pending_toggle_ = !pending_toggle_;
        down_ = true;
    }

    void RecordKeyUp(unsigned virtual_key) noexcept {
        if (virtual_key == virtual_key_) down_ = false;
    }

    void Reset() noexcept {
        pending_toggle_ = false;
        down_ = false;
        resume_ = true;
    }

    [[nodiscard]] bool Consume(
        bool recording_menu_key, bool focused, int asynchronous_key_state) noexcept {
        return Consume(recording_menu_key, focused, asynchronous_key_state, true);
    }

    [[nodiscard]] bool Consume(
        bool recording_menu_key, bool focused, int asynchronous_key_state,
        bool use_window_messages) noexcept {
        if (!focused) {
            Reset();
            return false;
        }
        // On return, baseline held keys but preserve taps delivered by the
        // focused window before this frame's first physical sample.
        const bool down = (asynchronous_key_state & 0x8000) != 0;
        const bool pressed = (use_window_messages && pending_toggle_) || (!resume_ && down && !down_);
        pending_toggle_ = false;
        resume_ = false;
        down_ = down;
        return !recording_menu_key && pressed;
    }

private:
    unsigned virtual_key_{};
    bool pending_toggle_{};
    bool down_{};
    bool resume_{};
};

// Retained for existing callers of the legacy polling helper.
[[nodiscard]] constexpr bool ShouldTogglePlatformMenus(
    bool recording_menu_key, int asynchronous_key_state) noexcept {
    return !recording_menu_key && (asynchronous_key_state & 1) != 0;
}

ABC_NAMESPACE_END
