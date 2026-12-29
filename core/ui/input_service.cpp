#include <abc/brand_config.hpp>
#include "abc/input_service.hpp"

#include "abc/plugin_scope.hpp"

#include <array>
#include <atomic>
#include <chrono>
#include <limits>
#include <mutex>
#include <unordered_map>
#include <utility>

ABC_NAMESPACE_BEGIN
namespace {

constexpr InputModifierMask kKnownModifiers =
    ToMask(InputModifier::Shift) |
    ToMask(InputModifier::Control) |
    ToMask(InputModifier::Alt) |
    ToMask(InputModifier::Super);

constexpr InputCaptureFlags kKnownCaptureFlags =
    ToFlags(InputCaptureFlag::Mouse) |
    ToFlags(InputCaptureFlag::Keyboard) |
    ToFlags(InputCaptureFlag::Text);

constexpr std::array<InputKey, 11> kModifierKeys{
    0x10, 0x11, 0x12, 0x5B, 0x5C, 0xA0, 0xA1, 0xA2, 0xA3, 0xA4, 0xA5,
};

constexpr std::int64_t kSnapshotDemandWindowMs = 2000;

[[nodiscard]] std::int64_t NowMilliseconds() noexcept {
    return std::chrono::duration_cast<std::chrono::milliseconds>(
        std::chrono::steady_clock::now().time_since_epoch()).count();
}

void IncrementMonotonic(std::uint64_t& value) noexcept {
    if (value != (std::numeric_limits<std::uint64_t>::max)()) ++value;
}

[[nodiscard]] InputModifierMask NormalizeModifiers(InputModifierMask modifiers) noexcept {
    return modifiers & kKnownModifiers;
}

[[nodiscard]] InputUiCaptureState NormalizeCapture(InputUiCaptureState capture) noexcept {
    capture.flags &= kKnownCaptureFlags;
    return capture;
}

[[nodiscard]] bool MatchesModifiers(
    const InputModifierMask required,
    const bool exact,
    const InputModifierMask actual) noexcept {
    return exact ? required == actual : (actual & required) == required;
}

[[nodiscard]] bool Conflicts(const HotkeySpec& left, const HotkeySpec& right) noexcept {
    if (left.trigger != right.trigger) return false;
    for (InputModifierMask modifiers{}; modifiers <= kKnownModifiers; ++modifiers) {
        if (MatchesModifiers(left.modifiers, left.exact_modifiers, modifiers) &&
            MatchesModifiers(right.modifiers, right.exact_modifiers, modifiers)) {
            return true;
        }
    }
    return false;
}

[[nodiscard]] bool IsUiCaptured(
    const InputUiCaptureState& capture, const InputControl control) noexcept {
    if (control.kind == InputControlKind::MouseButton) {
        return HasCaptureFlag(capture.flags, InputCaptureFlag::Mouse);
    }
    return HasCaptureFlag(capture.flags, InputCaptureFlag::Keyboard) ||
        HasCaptureFlag(capture.flags, InputCaptureFlag::Text);
}

[[nodiscard]] bool AllowsCapture(
    const HotkeyCapturePolicy policy,
    const InputUiCaptureState& capture,
    const InputControl control) noexcept {
    const bool captured = IsUiCaptured(capture, control);
    switch (policy) {
    case HotkeyCapturePolicy::RespectUiCapture:
        return !captured;
    case HotkeyCapturePolicy::AllowWhileUiCaptured:
        return true;
    case HotkeyCapturePolicy::OnlyWhileUiCaptured:
        return captured;
    }
    return false;
}

[[nodiscard]] bool ValidHotkeySpec(
    const HotkeySpec& spec, const HotkeyCallback& callback) noexcept {
    return !spec.id.empty() && IsValidInputControl(spec.trigger) &&
        (spec.modifiers & ~kKnownModifiers) == 0 && static_cast<bool>(callback);
}

void AppendTransitions(
    const InputSnapshot& previous,
    InputSnapshot& next,
    std::vector<InputTransition>& transitions,
    const bool suppress_pressed = false,
    const InputFrameState* events = nullptr) {
    next.pressed_keys.fill(false);
    next.released_keys.fill(false);
    next.pressed_mouse_buttons.fill(false);
    next.released_mouse_buttons.fill(false);

    // A new down edge on a held control implies a release before that press.
    const auto append = [&](InputControl control, bool held, bool down, bool press,
                            bool& pressed, bool& released) {
        if (press) {
            if (held) transitions.push_back({control, false, next.frame, next.sequence});
            transitions.push_back({control, true, next.frame, next.sequence});
            if (!down) transitions.push_back({control, false, next.frame, next.sequence});
            pressed = true;
            released = held || !down;
        } else if (held != down && !(down && suppress_pressed)) {
            pressed = down;
            released = !down;
            transitions.push_back({control, down, next.frame, next.sequence});
        }
    };
    for (std::size_t i = 1; i < kInputKeyCount; ++i) {
        append(InputControl::ForKey(static_cast<InputKey>(i)), previous.keys[i], next.keys[i],
               events && events->key_presses[i], next.pressed_keys[i], next.released_keys[i]);
    }
    for (std::size_t i{}; i < kInputMouseButtonCount; ++i) {
        append(InputControl::ForMouse(static_cast<InputMouseButton>(i)), previous.mouse_buttons[i],
               next.mouse_buttons[i], events && events->mouse_presses[i],
               next.pressed_mouse_buttons[i], next.released_mouse_buttons[i]);
    }
}

}  // namespace

class InputService::Impl final : public std::enable_shared_from_this<InputService::Impl> {
public:
    explicit Impl(HotkeyDispatcher dispatcher) : dispatcher_(std::move(dispatcher)) {}

    [[nodiscard]] InputFrameResult Advance(
        const InputFrameState& state, InputUiCaptureState capture) {
        std::vector<PendingDispatch> pending;
        InputFrameResult result;
        {
            std::scoped_lock lock(mutex_);

            InputSnapshot next = snapshot_;
            IncrementMonotonic(next.frame);
            IncrementMonotonic(next.sequence);
            next.timestamp_milliseconds = state.timestamp_milliseconds;
            next.modifiers = NormalizeModifiers(state.modifiers);
            next.mouse_x = state.mouse_x;
            next.mouse_y = state.mouse_y;
            next.mouse_delta_x = state.mouse_delta_x;
            next.mouse_delta_y = state.mouse_delta_y;
            next.mouse_wheel_delta = state.mouse_wheel_delta;
            next.keys = state.keys;
            next.keys[0] = false;
            next.mouse_buttons = state.mouse_buttons;

            std::vector<InputTransition> transitions;
            const bool regained_focus = state.window_focused && !window_focused_;
            window_focused_ = state.window_focused;
            // Baseline held controls on focus return. Fresh messages after
            // the reset still carry real presses and their original modifiers.
            AppendTransitions(snapshot_, next, transitions, regained_focus,
                              state.window_focused ? &state : nullptr);

            snapshot_ = next;
            transitions_ = transitions;
            capture_ = InputUiCaptureSnapshot{
                snapshot_.frame, NextCaptureSequenceLocked(), NormalizeCapture(capture)};

            result.snapshot = snapshot_;
            result.ui_capture = capture_;
            result.transitions = transitions_;
            if (state.window_focused && !result.transitions.empty())
                CollectDispatchesLocked(*capture_, state, result.transitions, pending);
        }
        Dispatch(std::move(pending));
        return result;
    }

    [[nodiscard]] InputFrameResult Reset(const InputResetReason reason) {
        std::scoped_lock lock(mutex_);

        InputSnapshot next = snapshot_;
        IncrementMonotonic(next.frame);
        IncrementMonotonic(next.sequence);
        IncrementMonotonic(next.reset_generation);
        next.modifiers = 0;
        next.mouse_x = 0.0F;
        next.mouse_y = 0.0F;
        next.mouse_delta_x = 0.0F;
        next.mouse_delta_y = 0.0F;
        next.mouse_wheel_delta = 0;
        next.keys.fill(false);
        next.mouse_buttons.fill(false);

        std::vector<InputTransition> transitions;
        AppendTransitions(snapshot_, next, transitions);
        snapshot_ = next;
        transitions_ = transitions;
        capture_.reset();
        IncrementMonotonic(capture_sequence_);
        if (reason == InputResetReason::FocusLost) window_focused_ = false;

        return {snapshot_, std::nullopt, transitions_, reason};
    }

    [[nodiscard]] std::optional<InputUiCaptureSnapshot> RecordCapture(
        InputUiCaptureState capture) {
        std::scoped_lock lock(mutex_);
        if (snapshot_.frame == 0) return std::nullopt;
        capture_ = InputUiCaptureSnapshot{
            snapshot_.frame, NextCaptureSequenceLocked(), NormalizeCapture(capture)};
        return capture_;
    }

    [[nodiscard]] InputSnapshot Snapshot() const {
        RecordSnapshotQuery();
        std::scoped_lock lock(mutex_);
        return snapshot_;
    }

    [[nodiscard]] std::vector<InputTransition> Transitions() const {
        RecordSnapshotQuery();
        std::scoped_lock lock(mutex_);
        return transitions_;
    }

    [[nodiscard]] std::optional<InputUiCaptureSnapshot> Capture() const {
        std::scoped_lock lock(mutex_);
        return capture_;
    }

    [[nodiscard]] bool WasPressed(const InputControl control) const {
        RecordSnapshotQuery();
        std::scoped_lock lock(mutex_);
        return snapshot_.WasPressed(control);
    }

    [[nodiscard]] bool WasReleased(const InputControl control) const {
        RecordSnapshotQuery();
        std::scoped_lock lock(mutex_);
        return snapshot_.WasReleased(control);
    }

    [[nodiscard]] HotkeyRegistrationResult Register(
        const std::shared_ptr<PluginScope>& scope,
        HotkeySpec spec,
        HotkeyCallback callback) {
        if (scope == nullptr) {
            return {HotkeyRegistrationStatus::ScopeUnavailable, {}, std::nullopt};
        }
        if (!ValidHotkeySpec(spec, callback)) {
            return {HotkeyRegistrationStatus::InvalidSpec, {}, std::nullopt};
        }

        const std::string resource_label = "input.hotkey:" + spec.id;
        auto entry = std::make_shared<Entry>();
        {
            std::scoped_lock lock(mutex_);
            if (!dispatcher_) {
                return {HotkeyRegistrationStatus::DispatcherUnavailable, {}, std::nullopt};
            }
            for (const auto& [unused_handle, existing] : hotkeys_) {
                static_cast<void>(unused_handle);
                if (!existing->active.load(std::memory_order_acquire)) continue;
                if (existing->owner == scope->Owner() &&
                    existing->generation == scope->Generation() &&
                    existing->spec.id == spec.id) {
                    return {HotkeyRegistrationStatus::Conflict, {}, HotkeyConflict{
                        HotkeyConflictKind::Identifier, existing->handle, existing->owner,
                        existing->generation, existing->spec.id, existing->spec}};
                }
                if (Conflicts(existing->spec, spec)) {
                    return {HotkeyRegistrationStatus::Conflict, {}, HotkeyConflict{
                        HotkeyConflictKind::Binding, existing->handle, existing->owner,
                        existing->generation, existing->spec.id, existing->spec}};
                }
            }

            entry->handle = {next_hotkey_++};
            entry->scope = scope;
            entry->owner = scope->Owner();
            entry->generation = scope->Generation();
            entry->spec = std::move(spec);
            entry->callback = std::move(callback);
            hotkeys_.emplace(entry->handle.value, entry);
        }

        const std::weak_ptr<Impl> weak_impl = weak_from_this();
        const std::weak_ptr<Entry> weak_entry = entry;
        std::uint64_t token{};
        try {
            token = scope->Register(
                PluginResourceKind::Input, resource_label,
                [weak_impl, weak_entry, handle = entry->handle] {
                    if (const auto locked_entry = weak_entry.lock()) {
                        locked_entry->active.store(false, std::memory_order_release);
                        locked_entry->registered.store(false, std::memory_order_release);
                    }
                    if (const auto locked_impl = weak_impl.lock()) {
                        locked_impl->Deactivate(handle);
                    }
                });
        } catch (...) {
            Deactivate(entry->handle);
            return {HotkeyRegistrationStatus::ScopeUnavailable, {}, std::nullopt};
        }

        if (token == 0) {
            Deactivate(entry->handle);
            return {HotkeyRegistrationStatus::ScopeUnavailable, {}, std::nullopt};
        }

        entry->resource_token.store(token, std::memory_order_release);
        {
            std::scoped_lock lock(mutex_);
            const auto found = hotkeys_.find(entry->handle.value);
            if (found == hotkeys_.end() || found->second.get() != entry.get() ||
                !entry->active.load(std::memory_order_acquire)) {
                if (found != hotkeys_.end() && found->second.get() == entry.get()) {
                    entry->active.store(false, std::memory_order_release);
                    entry->registered.store(false, std::memory_order_release);
                    if (entry->counted_as_active.exchange(false, std::memory_order_acq_rel)) {
                        active_hotkey_count_.fetch_sub(1, std::memory_order_release);
                    }
                    hotkeys_.erase(found);
                }
                return {HotkeyRegistrationStatus::ScopeUnavailable, {}, std::nullopt};
            }
            entry->registered.store(true, std::memory_order_release);
            if (!entry->counted_as_active.exchange(true, std::memory_order_acq_rel)) {
                active_hotkey_count_.fetch_add(1, std::memory_order_release);
            }
        }

        return {HotkeyRegistrationStatus::Registered, entry->handle, std::nullopt};
    }

    [[nodiscard]] bool Release(
        const std::shared_ptr<PluginScope>& scope, const HotkeyHandle handle) {
        if (scope == nullptr || !handle) return false;

        std::shared_ptr<Entry> entry;
        {
            std::scoped_lock lock(mutex_);
            const auto found = hotkeys_.find(handle.value);
            if (found == hotkeys_.end()) return false;
            entry = found->second;
            const auto registered_scope = entry->scope.lock();
            if (registered_scope == nullptr || registered_scope.get() != scope.get() ||
                entry->owner != scope->Owner() || entry->generation != scope->Generation()) {
                return false;
            }
        }

        const std::uint64_t token = entry->resource_token.load(std::memory_order_acquire);
        if (token == 0) return false;
        const bool released = scope->Release(token);
        Deactivate(handle);
        return released;
    }

    [[nodiscard]] std::size_t HotkeyCount() const {
        std::scoped_lock lock(mutex_);
        std::size_t count{};
        for (const auto& [unused_handle, entry] : hotkeys_) {
            static_cast<void>(unused_handle);
            if (entry->active.load(std::memory_order_acquire) &&
                entry->registered.load(std::memory_order_acquire)) {
                ++count;
            }
        }
        return count;
    }

    [[nodiscard]] InputPollingInterest PollingInterest() const {
        InputPollingInterest interest;
        const std::int64_t deadline =
            snapshot_poll_deadline_ms_.load(std::memory_order_acquire);
        if (deadline != 0 && NowMilliseconds() <= deadline) {
            interest.full_key_snapshot = true;
            return interest;
        }
        if (active_hotkey_count_.load(std::memory_order_acquire) == 0) {
            return interest;
        }
        bool need_modifiers{};
        std::scoped_lock lock(mutex_);
        for (const auto& [unused_handle, entry] : hotkeys_) {
            static_cast<void>(unused_handle);
            if (!entry->active.load(std::memory_order_acquire) ||
                !entry->registered.load(std::memory_order_acquire)) {
                continue;
            }
            const InputControl trigger = entry->spec.trigger;
            if (trigger.kind == InputControlKind::Key && trigger.code < kInputKeyCount) {
                interest.watched_keys[trigger.code] = true;
            } else if (trigger.kind == InputControlKind::MouseButton &&
                       trigger.code < kInputMouseButtonCount) {
                interest.watched_mouse_buttons[trigger.code] = true;
            }
            if (entry->spec.exact_modifiers || entry->spec.modifiers != 0) {
                need_modifiers = true;
            }
        }
        if (need_modifiers) {
            for (const InputKey key : kModifierKeys) {
                interest.watched_keys[key] = true;
            }
        }
        return interest;
    }

    [[nodiscard]] bool ConsumesGameKey(InputKey key,InputModifierMask modifiers,InputUiCaptureState capture) const {
        std::scoped_lock lock(mutex_);
        const auto control = InputControl::ForKey(key);
        for (const auto& [unused,entry] : hotkeys_) {
            if (entry->spec.consume_game_input && entry->active.load(std::memory_order_acquire) &&
                entry->registered.load(std::memory_order_acquire) && entry->spec.trigger == control &&
                MatchesModifiers(entry->spec.modifiers,entry->spec.exact_modifiers,modifiers) &&
                AllowsCapture(entry->spec.capture_policy,capture,control)) return true;
        }
        return false;
    }
    void DeactivateAll() noexcept {
        std::unordered_map<std::uint64_t, std::shared_ptr<Entry>> entries;
        {
            std::scoped_lock lock(mutex_);
            for (const auto& [unused_handle, entry] : hotkeys_) {
                static_cast<void>(unused_handle);
                entry->active.store(false, std::memory_order_release);
                entry->registered.store(false, std::memory_order_release);
                entry->counted_as_active.store(false, std::memory_order_release);
            }
            active_hotkey_count_.store(0, std::memory_order_release);
            entries.swap(hotkeys_);
        }
    }

private:
    struct Entry final {
        HotkeyHandle handle;
        std::weak_ptr<PluginScope> scope;
        std::string owner;
        std::uint64_t generation{};
        HotkeySpec spec;
        HotkeyCallback callback;
        std::atomic_bool active{true};
        std::atomic_bool registered{};
        std::atomic_bool counted_as_active{};
        std::atomic<std::uint64_t> resource_token{};
    };

    // Opens the full-key polling window for subsequent frames; a cold one-shot
    // call after idle returns the latest published snapshot without blocking.
    void RecordSnapshotQuery() const noexcept {
        snapshot_poll_deadline_ms_.store(
            NowMilliseconds() + kSnapshotDemandWindowMs, std::memory_order_release);
    }

    struct PendingDispatch final {
        std::string owner;
        std::uint64_t generation{};
        std::weak_ptr<Entry> entry;
        HotkeyEvent event;
    };

    [[nodiscard]] std::uint64_t NextCaptureSequenceLocked() noexcept {
        IncrementMonotonic(capture_sequence_);
        return capture_sequence_;
    }

    void CollectDispatchesLocked(
        const InputUiCaptureSnapshot& capture,
        const InputFrameState& state,
        const std::vector<InputTransition>& transitions,
        std::vector<PendingDispatch>& pending) const {
        for (const InputTransition& transition : transitions) {
            if (!transition.pressed) continue;
            const auto& control = transition.control;
            const auto pressed = control.kind == InputControlKind::Key
                ? state.key_presses[control.code] : state.mouse_presses[control.code];
            const auto modifiers = pressed ? InputModifierMask{*pressed} : snapshot_.modifiers;
            for (const auto& [unused_handle, entry] : hotkeys_) {
                static_cast<void>(unused_handle);
                if (!entry->active.load(std::memory_order_acquire) ||
                    !entry->registered.load(std::memory_order_acquire) ||
                    entry->spec.trigger != transition.control ||
                    !MatchesModifiers(
                        entry->spec.modifiers, entry->spec.exact_modifiers,
                        modifiers) ||
                    !AllowsCapture(
                        entry->spec.capture_policy, capture.state, transition.control)) {
                    continue;
                }
                pending.push_back({
                    entry->owner, entry->generation, entry,
                    {entry->handle, snapshot_, transition, capture}});
            }
        }
    }

    void Dispatch(std::vector<PendingDispatch> pending) const {
        if (!dispatcher_) return;
        for (PendingDispatch& next : pending) {
            try {
                dispatcher_(
                    next.owner, next.generation,
                    [entry = next.entry, event = std::move(next.event)]() mutable {
                        const auto locked_entry = entry.lock();
                        if (locked_entry == nullptr ||
                            !locked_entry->active.load(std::memory_order_acquire) ||
                            !locked_entry->registered.load(std::memory_order_acquire)) {
                            return;
                        }
                        const auto scope = locked_entry->scope.lock();
                        if (scope == nullptr || scope->Owner() != locked_entry->owner ||
                            scope->Generation() != locked_entry->generation) {
                            return;
                        }
                        auto lease = scope->AcquireCallback(locked_entry->generation);
                        if (!lease ||
                            !locked_entry->active.load(std::memory_order_acquire) ||
                            !locked_entry->registered.load(std::memory_order_acquire)) {
                            return;
                        }
                        try {
                            locked_entry->callback(event);
                        } catch (...) {
                        }
                    });
            } catch (...) {
                // Input ingress must never fall back to a direct plugin callback.
            }
        }
    }

    void Deactivate(const HotkeyHandle handle) noexcept {
        std::shared_ptr<Entry> entry;
        {
            std::scoped_lock lock(mutex_);
            const auto found = hotkeys_.find(handle.value);
            if (found == hotkeys_.end()) return;
            entry = std::move(found->second);
            entry->active.store(false, std::memory_order_release);
            entry->registered.store(false, std::memory_order_release);
            if (entry->counted_as_active.exchange(false, std::memory_order_acq_rel)) {
                active_hotkey_count_.fetch_sub(1, std::memory_order_release);
            }
            hotkeys_.erase(found);
        }
    }

    mutable std::mutex mutex_;
    HotkeyDispatcher dispatcher_;
    InputSnapshot snapshot_;
    std::vector<InputTransition> transitions_;
    std::optional<InputUiCaptureSnapshot> capture_;
    bool window_focused_{true};
    std::uint64_t capture_sequence_{};
    std::unordered_map<std::uint64_t, std::shared_ptr<Entry>> hotkeys_;
    std::uint64_t next_hotkey_{1};
    std::atomic_size_t active_hotkey_count_{0};
    mutable std::atomic_int64_t snapshot_poll_deadline_ms_{0};
};

InputService::InputService(HotkeyDispatcher dispatcher)
    : impl_(std::make_shared<Impl>(std::move(dispatcher))) {}

InputService::~InputService() {
    if (impl_ != nullptr) impl_->DeactivateAll();
}

InputFrameResult InputService::AdvanceFrame(
    const InputFrameState& state, InputUiCaptureState capture) {
    return impl_->Advance(state, capture);
}

InputFrameResult InputService::Reset(const InputResetReason reason) {
    return impl_->Reset(reason);
}

InputFrameResult InputService::OnDeviceReset() {
    return impl_->Reset(InputResetReason::DeviceReset);
}

std::optional<InputUiCaptureSnapshot> InputService::RecordUiCapture(
    InputUiCaptureState capture) {
    return impl_->RecordCapture(capture);
}

InputSnapshot InputService::Snapshot() const {
    return impl_->Snapshot();
}

std::vector<InputTransition> InputService::Transitions() const {
    return impl_->Transitions();
}

std::optional<InputUiCaptureSnapshot> InputService::UiCapture() const {
    return impl_->Capture();
}

bool InputService::WasPressed(const InputControl control) const {
    return impl_->WasPressed(control);
}

bool InputService::WasReleased(const InputControl control) const {
    return impl_->WasReleased(control);
}

HotkeyRegistrationResult InputService::RegisterHotkey(
    const std::shared_ptr<PluginScope>& scope,
    HotkeySpec spec,
    HotkeyCallback callback) {
    return impl_->Register(scope, std::move(spec), std::move(callback));
}

bool InputService::ReleaseHotkey(
    const std::shared_ptr<PluginScope>& scope, const HotkeyHandle handle) {
    return impl_->Release(scope, handle);
}

std::size_t InputService::HotkeyCount() const {
    return impl_->HotkeyCount();
}

InputPollingInterest InputService::PollingInterest() const {
    return impl_->PollingInterest();
}

bool InputService::ConsumesGameKey(InputKey key, InputModifierMask modifiers, InputUiCaptureState capture) const {
    return impl_->ConsumesGameKey(key, modifiers, capture);
}

ABC_NAMESPACE_END
