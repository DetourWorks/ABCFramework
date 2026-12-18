#pragma once
#include <abc/brand_config.hpp>
#include <abc/plugin_ui_contracts.hpp>
ABC_NAMESPACE_BEGIN

class InputService final : public abc::IPluginInputService {
public:
    explicit InputService(HotkeyDispatcher dispatcher);
    ~InputService();

    InputService(const InputService&) = delete;
    InputService& operator=(const InputService&) = delete;
    InputService(InputService&&) = delete;
    InputService& operator=(InputService&&) = delete;

    // Publishes one complete normalized state and derives the frame's edges.
    // The capture argument is evaluated against hotkeys synchronously with this
    // ingress; a later RecordUiCapture call never changes already queued work.
    [[nodiscard]] InputFrameResult AdvanceFrame(
        const InputFrameState& state, InputUiCaptureState capture = {});
    [[nodiscard]] InputFrameResult Reset(
        InputResetReason reason = InputResetReason::Explicit);
    [[nodiscard]] InputFrameResult OnDeviceReset();

    // Render/UI code may publish a newer frame-local arbitration result without
    // mutating persistent key or mouse state. It returns nullopt before input
    // has published its first frame.
    [[nodiscard]] std::optional<InputUiCaptureSnapshot> RecordUiCapture(
        InputUiCaptureState capture);
    // Snapshot/transition/edge queries renew the 2000 ms full-key polling window
    // on demand without blocking; after an idle period, the first call returns
    // the latest published snapshot and subsequent frames are full-polled.
    [[nodiscard]] InputSnapshot Snapshot() const;
    [[nodiscard]] std::vector<InputTransition> Transitions() const;
    [[nodiscard]] std::optional<InputUiCaptureSnapshot> UiCapture() const;
    [[nodiscard]] bool WasPressed(InputControl control) const;
    [[nodiscard]] bool WasReleased(InputControl control) const;

    [[nodiscard]] HotkeyRegistrationResult RegisterHotkey(
        const std::shared_ptr<PluginScope>& scope,
        HotkeySpec spec,
        HotkeyCallback callback);
    [[nodiscard]] bool ReleaseHotkey(
        const std::shared_ptr<PluginScope>& scope, HotkeyHandle handle);
    [[nodiscard]] std::size_t HotkeyCount() const;
    [[nodiscard]] InputPollingInterest PollingInterest() const;
    [[nodiscard]] bool ConsumesGameKey(InputKey key, InputModifierMask modifiers, InputUiCaptureState capture) const;

private:
    class Impl;
    std::shared_ptr<Impl> impl_;
};

ABC_NAMESPACE_END
