#pragma once
#include <abc/plugin_scope.hpp>
#include <array>
#include <compare>
#include <cstddef>
#include <cstdint>
#include <filesystem>
#include <functional>
#include <memory>
#include <optional>
#include <span>
#include <string>
#include <utility>
#include <vector>
ABC_NAMESPACE_BEGIN
// Input adapters normalize platform-specific scan codes before publishing them
// here. Values are host-defined canonical key codes, not Win32 virtual keys.
using InputKey = std::uint16_t;
inline constexpr std::size_t kInputKeyCount = 256;
inline constexpr std::size_t kInputMouseButtonCount = 8;

enum class InputMouseButton : std::uint8_t {
    Left = 0,
    Right = 1,
    Middle = 2,
    X1 = 3,
    X2 = 4,
    Button6 = 5,
    Button7 = 6,
    Button8 = 7,
};

enum class InputModifier : std::uint32_t {
    None = 0,
    Shift = 1U << 0U,
    Control = 1U << 1U,
    Alt = 1U << 2U,
    Super = 1U << 3U,
};

using InputModifierMask = std::uint32_t;

[[nodiscard]] constexpr InputModifierMask ToMask(InputModifier modifier) noexcept {
    return static_cast<InputModifierMask>(modifier);
}

[[nodiscard]] constexpr InputModifierMask operator|(
    InputModifier left, InputModifier right) noexcept {
    return ToMask(left) | ToMask(right);
}

[[nodiscard]] constexpr bool HasModifier(
    InputModifierMask modifiers, InputModifier modifier) noexcept {
    return (modifiers & ToMask(modifier)) != 0;
}

enum class InputCaptureFlag : std::uint32_t {
    None = 0,
    Mouse = 1U << 0U,
    Keyboard = 1U << 1U,
    Text = 1U << 2U,
};

using InputCaptureFlags = std::uint32_t;

[[nodiscard]] constexpr InputCaptureFlags ToFlags(InputCaptureFlag flag) noexcept {
    return static_cast<InputCaptureFlags>(flag);
}

[[nodiscard]] constexpr InputCaptureFlags operator|(
    InputCaptureFlag left, InputCaptureFlag right) noexcept {
    return ToFlags(left) | ToFlags(right);
}

[[nodiscard]] constexpr bool HasCaptureFlag(
    InputCaptureFlags flags, InputCaptureFlag flag) noexcept {
    return (flags & ToFlags(flag)) != 0;
}

enum class InputControlKind : std::uint8_t {
    Key,
    MouseButton,
};

struct InputControl final {
    InputControlKind kind{InputControlKind::Key};
    std::uint16_t code{};

    [[nodiscard]] static constexpr InputControl ForKey(InputKey key) noexcept {
        return {InputControlKind::Key, key};
    }

    [[nodiscard]] static constexpr InputControl ForMouse(
        InputMouseButton button) noexcept {
        return {InputControlKind::MouseButton, static_cast<std::uint16_t>(button)};
    }

    [[nodiscard]] friend constexpr bool operator==(
        InputControl left, InputControl right) noexcept {
        return left.kind == right.kind && left.code == right.code;
    }

    [[nodiscard]] friend constexpr bool operator!=(
        InputControl left, InputControl right) noexcept {
        return !(left == right);
    }
};

[[nodiscard]] constexpr bool IsValidInputControl(InputControl control) noexcept {
    return (control.kind == InputControlKind::Key && control.code != 0 &&
            control.code < kInputKeyCount) ||
        (control.kind == InputControlKind::MouseButton &&
            control.code < kInputMouseButtonCount);
}

[[nodiscard]] constexpr InputControl InputControlForVirtualKey(std::uint16_t key) noexcept {
    switch (key) {
    case 0x01: return InputControl::ForMouse(InputMouseButton::Left);
    case 0x02: return InputControl::ForMouse(InputMouseButton::Right);
    case 0x04: return InputControl::ForMouse(InputMouseButton::Middle);
    case 0x05: return InputControl::ForMouse(InputMouseButton::X1);
    case 0x06: return InputControl::ForMouse(InputMouseButton::X2);
    default: return InputControl::ForKey(key);
    }
}

struct InputSnapshot final {
    std::uint64_t frame{};
    std::uint64_t sequence{};
    std::uint64_t reset_generation{};
    std::uint64_t timestamp_milliseconds{};
    InputModifierMask modifiers{};
    float mouse_x{};
    float mouse_y{};
    float mouse_delta_x{};
    float mouse_delta_y{};
    std::int32_t mouse_wheel_delta{};
    std::array<bool, kInputKeyCount> keys{};
    std::array<bool, kInputKeyCount> pressed_keys{};
    std::array<bool, kInputKeyCount> released_keys{};
    std::array<bool, kInputMouseButtonCount> mouse_buttons{};
    std::array<bool, kInputMouseButtonCount> pressed_mouse_buttons{};
    std::array<bool, kInputMouseButtonCount> released_mouse_buttons{};

    [[nodiscard]] bool IsDown(InputControl control) const noexcept;
    [[nodiscard]] bool WasPressed(InputControl control) const noexcept;
    [[nodiscard]] bool WasReleased(InputControl control) const noexcept;
};

// Normalized state at input ingress. Message-based hosts can also report
// presses completed between two samples, including their original modifiers.
struct InputFrameState final {
    std::uint64_t timestamp_milliseconds{};
    InputModifierMask modifiers{};
    float mouse_x{};
    float mouse_y{};
    float mouse_delta_x{};
    float mouse_delta_y{};
    std::int32_t mouse_wheel_delta{};
    std::array<bool, kInputKeyCount> keys{};
    std::array<bool, kInputMouseButtonCount> mouse_buttons{};
    bool window_focused{true};
    // A zero mask is a plain press. An empty optional means no down event.
    std::array<std::optional<std::uint8_t>, kInputKeyCount> key_presses{};
    std::array<std::optional<std::uint8_t>, kInputMouseButtonCount> mouse_presses{};
};

// UI data is only an ingress-time routing decision. It is intentionally absent
// from InputSnapshot and expires when the next input frame is published.
struct InputUiCaptureState final {
    InputCaptureFlags flags{};
    bool item_hovered{};
    bool window_focused{};
    bool item_active{};
};

struct InputUiCaptureSnapshot final {
    std::uint64_t frame{};
    std::uint64_t sequence{};
    InputUiCaptureState state;
};

struct InputTransition final {
    InputControl control;
    bool pressed{};
    std::uint64_t frame{};
    std::uint64_t sequence{};
};

enum class InputResetReason : std::uint8_t {
    None,
    Explicit,
    FocusLost,
    DeviceReset,
};

struct InputFrameResult final {
    InputSnapshot snapshot;
    std::optional<InputUiCaptureSnapshot> ui_capture;
    std::vector<InputTransition> transitions;
    InputResetReason reset_reason{InputResetReason::None};
};

struct InputPollingInterest final {
    bool full_key_snapshot{};
    std::array<bool, kInputKeyCount> watched_keys{};
    std::array<bool, kInputMouseButtonCount> watched_mouse_buttons{};
};

struct HotkeyHandle final {
    std::uint64_t value{};

    [[nodiscard]] explicit operator bool() const noexcept { return value != 0; }
    [[nodiscard]] friend constexpr bool operator==(
        HotkeyHandle left, HotkeyHandle right) noexcept {
        return left.value == right.value;
    }

    [[nodiscard]] friend constexpr bool operator!=(
        HotkeyHandle left, HotkeyHandle right) noexcept {
        return !(left == right);
    }
};

enum class HotkeyCapturePolicy : std::uint8_t {
    RespectUiCapture,
    AllowWhileUiCaptured,
    OnlyWhileUiCaptured,
};

struct HotkeySpec final {
    std::string id;
    InputControl trigger;
    InputModifierMask modifiers{};
    bool exact_modifiers{true};
    HotkeyCapturePolicy capture_policy{HotkeyCapturePolicy::RespectUiCapture};
    bool consume_game_input{};
};

struct HotkeyEvent final {
    HotkeyHandle handle;
    InputSnapshot snapshot;
    InputTransition transition;
    InputUiCaptureSnapshot ui_capture;
};

using HotkeyCallback = std::function<void(const HotkeyEvent&)>;

// Implementations must enqueue callback on their chosen execution domain. The
// InputService never invokes plugin callbacks itself or waits for this function.
using HotkeyDispatcher = std::function<void(
    std::string owner, std::uint64_t generation, std::function<void()> callback)>;

enum class HotkeyRegistrationStatus : std::uint8_t {
    Registered,
    InvalidSpec,
    ScopeUnavailable,
    DispatcherUnavailable,
    Conflict,
};

enum class HotkeyConflictKind : std::uint8_t {
    Binding,
    Identifier,
};

struct HotkeyConflict final {
    HotkeyConflictKind kind{HotkeyConflictKind::Binding};
    HotkeyHandle existing;
    std::string owner;
    std::uint64_t generation{};
    std::string id;
    HotkeySpec spec;
};

struct HotkeyRegistrationResult final {
    HotkeyRegistrationStatus status{HotkeyRegistrationStatus::InvalidSpec};
    HotkeyHandle handle;
    std::optional<HotkeyConflict> conflict;

    [[nodiscard]] explicit operator bool() const noexcept {
        return status == HotkeyRegistrationStatus::Registered;
    }
};

// Host-owned input state. The constructor receives a non-blocking dispatcher
// adapter, typically a RuntimeDispatchers::Post wrapper targeting Lifecycle.

class IPluginInputService {
public:
    virtual ~IPluginInputService() = default;
    [[nodiscard]] virtual InputFrameResult AdvanceFrame(
        const InputFrameState& state, InputUiCaptureState capture = {}) = 0;
    [[nodiscard]] virtual InputFrameResult Reset(
        InputResetReason reason = InputResetReason::Explicit) = 0;
    [[nodiscard]] virtual InputFrameResult OnDeviceReset() = 0;
    [[nodiscard]] virtual std::optional<InputUiCaptureSnapshot> RecordUiCapture(
        InputUiCaptureState capture) = 0;
    [[nodiscard]] virtual InputSnapshot Snapshot() const = 0;
    [[nodiscard]] virtual std::vector<InputTransition> Transitions() const = 0;
    [[nodiscard]] virtual std::optional<InputUiCaptureSnapshot> UiCapture() const = 0;
    [[nodiscard]] virtual bool WasPressed(InputControl control) const = 0;
    [[nodiscard]] virtual bool WasReleased(InputControl control) const = 0;
    [[nodiscard]] virtual HotkeyRegistrationResult RegisterHotkey(
        const std::shared_ptr<PluginScope>& scope,
        HotkeySpec spec,
        HotkeyCallback callback) = 0;
    [[nodiscard]] virtual bool ReleaseHotkey(
        const std::shared_ptr<PluginScope>& scope, HotkeyHandle handle) = 0;
    [[nodiscard]] virtual std::size_t HotkeyCount() const = 0;
    [[nodiscard]] virtual bool ConsumesGameKey(InputKey,InputModifierMask,InputUiCaptureState) const { return false; }
    [[nodiscard]] virtual InputPollingInterest PollingInterest() const { InputPollingInterest result; result.full_key_snapshot = true; return result; }
};

// Process-local opaque token. Every operation also requires the PluginScope
// that created it, so a token cannot cross a plugin generation boundary.
struct UiResourceHandle final {
    std::uint64_t id{};

    [[nodiscard]] explicit operator bool() const noexcept { return id != 0; }
    auto operator<=>(const UiResourceHandle&) const = default;
};

// Host-only token used to reserve capacity before an ABI adapter copies or a
// Worker allocates a staged resource payload. Tokens are one-shot: a matching
// Request* call consumes them, otherwise ReleaseStaging returns the capacity.
struct UiResourceStagingReservation final {
    std::uint64_t id{};
    std::size_t bytes{};

    [[nodiscard]] explicit operator bool() const noexcept { return id != 0; }
    auto operator<=>(const UiResourceStagingReservation&) const = default;
};

inline constexpr std::size_t kDefaultUiResourceStagingByteBudget =
    256U * 1024U * 1024U;

enum class UiResourceKind : std::uint8_t {
    Window,
    Font,
    Texture,
};

// Font and texture resources are intentionally backend-neutral. A render host
// changes their state as device generations are lost and rebuilt.
enum class UiResourceState : std::uint8_t {
    Queued,
    Ready,
    Failed,
    StaleDevice,
    Revoked,
};

enum class UiGlyphRange : std::uint32_t {
    Default = 0,
    Latin = 1,
    Cyrillic = 2,
    Japanese = 3,
    ChineseFull = 4,
    PrivateUse = 5,
};

enum class UiTextureFormat : std::uint32_t {
    Auto = 0,
    Rgba8 = 1,
    SharedD3D12 = 2,
};

struct UiWindowConstraints final {
    float minimum_width{};
    float minimum_height{};
    // A zero maximum means unbounded.
    float maximum_width{};
    float maximum_height{};
};

// This is a C++ host descriptor rather than an ImGui type. The proxy layer can
// map the public Window service descriptor to this shape without leaking UI
// implementation details.
struct UiWindowRequest final {
    std::string id;
    std::string title;
    std::uint32_t flags{};
    bool persist_settings{true};
    float initial_width{};
    float initial_height{};
    UiWindowConstraints constraints;
    bool default_open{true};
};

// Internal begin_window request. Consume before passing flags to ImGui.
inline constexpr std::uint32_t kPresentHostWindow = 1U << 30U;

struct UiWindowPersistentState final {
    std::string stable_id;
    bool open{true};
    float width{};
    float height{};
    UiWindowConstraints constraints;
};

struct UiWindowSnapshot final {
    UiResourceHandle handle;
    std::string owner;
    std::uint64_t generation{};
    std::string stable_id;
    std::string title;
    std::uint32_t flags{};
    bool open{};
    float width{};
    float height{};
    UiWindowConstraints constraints;
};

struct UiWindowGroupState final {
    std::size_t window_count{};
    std::size_t open_window_count{};
};

struct UiFontRequest final {
    // The plugin adapter records this internal source boundary. The registry
    // retains it for the Worker, which opens package files only after it has
    // admitted the asynchronous request.
    std::filesystem::path package_directory;
    std::string relative_path;
    // Worker-owned staging bytes. The render backend consumes this copy when
    // rebuilding the host font atlas and never reads the package filesystem.
    std::vector<std::uint8_t> encoded_bytes;
    std::uint32_t flags{};
    float size_pixels{};
    float scale{1.0F};
    UiGlyphRange glyph_range{UiGlyphRange::Default};
};

struct UiTextureRequest final {
    // Empty for caller-owned bytes and direct host fixtures. A non-empty value
    // requires the Worker to re-open relative_path through package confinement.
    std::filesystem::path package_directory;
    std::string relative_path;
    // The registry takes ownership of encoded bytes. It does not decode or
    // upload them; a later worker/render proxy consumes this descriptor.
    std::vector<std::uint8_t> encoded_bytes;
    std::uint32_t flags{};
    UiTextureFormat format{UiTextureFormat::Auto};
    std::uint32_t width{};
    std::uint32_t height{};
    // Host-owned duplicate of a shared NT handle. The opaque ownership type
    // keeps this registry independent of D3D and game-specific objects.
    std::shared_ptr<void> shared_d3d12_handle;
};

// An internal transfer from the image worker. The cache keys travel with
// the bytes they were computed from. Only the registry can consume them.
class PreparedUiTexture final {
public:
    explicit PreparedUiTexture(UiTextureRequest request) noexcept;
    PreparedUiTexture(PreparedUiTexture&&) noexcept = default;
    PreparedUiTexture& operator=(PreparedUiTexture&&) noexcept = default;

private:
    friend class IPluginUiResourceRegistry;
    friend class UiResourceRegistry;
    UiTextureRequest request_;
    std::array<std::uint64_t, 2> fingerprints_;
};

struct UiResourceSnapshot final {
    UiResourceHandle handle;
    // Canonical logical resource identity shared by duplicate font/texture
    // leases. Windows do not have a shared backend resource and use zero.
    std::uint64_t resource_id{};
    UiResourceKind kind{UiResourceKind::Window};
    std::string owner;
    std::uint64_t generation{};
    UiResourceState state{UiResourceState::Revoked};
    std::uint64_t device_generation{};
    std::size_t references{};
    std::size_t staged_bytes{};
    std::size_t reserved_staging_bytes{};
    float effective_font_size_pixels{};
    float font_scale{1.0F};
    UiGlyphRange font_glyph_range{UiGlyphRange::Default};
    UiTextureFormat texture_format{UiTextureFormat::Auto};
    std::uint32_t texture_width{};
    std::uint32_t texture_height{};
    // Pin immutable input for the raster worker without copying a font on Render.
    std::shared_ptr<const std::vector<std::uint8_t>> font_bytes;
};

struct UiFontSnapshot final {
    UiResourceSnapshot resource;
    UiFontRequest request;
    float effective_size_pixels{};
    float scale{1.0F};
};

struct UiTextureSnapshot final {
    UiResourceSnapshot resource;
    UiTextureRequest request;
    std::size_t byte_size{};
    std::uint32_t width{};
    std::uint32_t height{};
};

// Thread-safe process-lifetime registry for the logical UI resources owned by
// plugin scopes. It deliberately has no ImGui or D3D dependency.

class IPluginUiResourceRegistry {
public:
    virtual ~IPluginUiResourceRegistry() = default;
    [[nodiscard]] virtual UiResourceHandle RegisterWindow(
        const std::shared_ptr<PluginScope>& scope, UiWindowRequest request) = 0;
    [[nodiscard]] virtual bool OpenWindow(
        const std::shared_ptr<PluginScope>& scope, UiResourceHandle handle) = 0;
    [[nodiscard]] virtual bool CloseWindow(
        const std::shared_ptr<PluginScope>& scope, UiResourceHandle handle) = 0;
    [[nodiscard]] virtual bool ToggleWindow(
        const std::shared_ptr<PluginScope>& scope, UiResourceHandle handle) = 0;
    [[nodiscard]] virtual bool ShouldDrawWindow(
        const std::shared_ptr<PluginScope>& scope, UiResourceHandle handle) const = 0;
    [[nodiscard]] virtual bool SetWindowConstraints(
        const std::shared_ptr<PluginScope>& scope, UiResourceHandle handle,
        UiWindowConstraints constraints) = 0;
    [[nodiscard]] virtual bool SetWindowSize(
        const std::shared_ptr<PluginScope>& scope, UiResourceHandle handle,
        float width, float height) = 0;
    [[nodiscard]] virtual std::optional<UiWindowSnapshot> WindowState(
        const std::shared_ptr<PluginScope>& scope, UiResourceHandle handle) const = 0;
    [[nodiscard]] virtual UiWindowGroupState WindowGroupState(
        const std::shared_ptr<PluginScope>& scope) const noexcept = 0;
    [[nodiscard]] virtual bool SetWindowGroupOpen(
        const std::shared_ptr<PluginScope>& scope, bool open) noexcept = 0;
    [[nodiscard]] virtual std::vector<UiWindowPersistentState> ExportPersistentWindowState() const = 0;
    [[nodiscard]] virtual bool ImportPersistentWindowState(
        std::vector<UiWindowPersistentState> state) = 0;
    [[nodiscard]] virtual UiResourceStagingReservation ReserveStaging(std::size_t byte_count) noexcept = 0;
    [[nodiscard]] virtual bool ReleaseStaging(UiResourceStagingReservation reservation) noexcept = 0;
    [[nodiscard]] virtual bool ReserveResourceStaging(
        const std::shared_ptr<PluginScope>& scope, UiResourceHandle handle,
        std::size_t byte_count) noexcept = 0;
    [[nodiscard]] virtual std::size_t StagingBytesInUse() const noexcept = 0;
    [[nodiscard]] virtual std::size_t StagingByteBudget() const noexcept = 0;
    [[nodiscard]] virtual UiResourceHandle RequestFont(
        const std::shared_ptr<PluginScope>& scope, UiFontRequest request,
        UiResourceStagingReservation reservation = {}) = 0;
    [[nodiscard]] virtual UiResourceHandle RequestTexture(
        const std::shared_ptr<PluginScope>& scope, UiTextureRequest request,
        UiResourceStagingReservation reservation = {}) = 0;
    [[nodiscard]] virtual UiResourceHandle RequestPreparedTexture(
        const std::shared_ptr<PluginScope>& scope, PreparedUiTexture texture) {
        return RequestTexture(scope, std::move(texture.request_));
    }
    [[nodiscard]] virtual std::optional<UiFontSnapshot> FontState(
        const std::shared_ptr<PluginScope>& scope, UiResourceHandle handle) const = 0;
    [[nodiscard]] virtual std::optional<UiTextureSnapshot> TextureState(
        const std::shared_ptr<PluginScope>& scope, UiResourceHandle handle) const = 0;
    [[nodiscard]] virtual std::optional<UiFontRequest> FontRequest(
        const std::shared_ptr<PluginScope>& scope, UiResourceHandle handle) const = 0;
    [[nodiscard]] virtual std::optional<UiTextureRequest> TextureRequest(
        const std::shared_ptr<PluginScope>& scope, UiResourceHandle handle) const = 0;
    [[nodiscard]] virtual bool SetFontData(
        const std::shared_ptr<PluginScope>& scope, UiResourceHandle handle,
        std::vector<std::uint8_t> encoded_bytes) noexcept = 0;
    [[nodiscard]] virtual bool SetTextureData(
        const std::shared_ptr<PluginScope>& scope, UiResourceHandle handle,
        std::vector<std::uint8_t> encoded_bytes, UiTextureFormat format,
        std::uint32_t width, std::uint32_t height) noexcept = 0;
    [[nodiscard]] virtual std::optional<UiResourceSnapshot> ResourceState(
        const std::shared_ptr<PluginScope>& scope, UiResourceHandle handle) const = 0;
    [[nodiscard]] virtual std::vector<UiResourceSnapshot> Resources(
        const std::shared_ptr<PluginScope>& scope) const = 0;
    [[nodiscard]] virtual std::size_t ResourceLeaseCount() const noexcept = 0;
    [[nodiscard]] virtual bool IsResourceLive(std::uint64_t resource_id) const noexcept = 0;
    [[nodiscard]] virtual bool MarkFontFailed(
        const std::shared_ptr<PluginScope>& scope, UiResourceHandle handle) noexcept = 0;
    [[nodiscard]] virtual bool MarkTextureFailed(
        const std::shared_ptr<PluginScope>& scope, UiResourceHandle handle) noexcept = 0;
    [[nodiscard]] virtual bool MarkFontReady(
        const std::shared_ptr<PluginScope>& scope, UiResourceHandle handle,
        std::uint64_t device_generation) noexcept = 0;
    [[nodiscard]] virtual bool MarkTextureReady(
        const std::shared_ptr<PluginScope>& scope, UiResourceHandle handle,
        std::uint64_t device_generation, std::uint32_t width, std::uint32_t height) noexcept = 0;
    [[nodiscard]] virtual bool RetryFont(
        const std::shared_ptr<PluginScope>& scope, UiResourceHandle handle) noexcept = 0;
    [[nodiscard]] virtual bool RetryTexture(
        const std::shared_ptr<PluginScope>& scope, UiResourceHandle handle) noexcept = 0;
    [[nodiscard]] virtual bool SetHostFontScale(float scale) noexcept = 0;
    [[nodiscard]] virtual std::uint64_t DeviceGeneration() const noexcept = 0;
    [[nodiscard]] virtual std::uint64_t InvalidateDeviceResources() noexcept = 0;
    [[nodiscard]] virtual bool RebuildDeviceResources(std::uint64_t generation) noexcept = 0;
    [[nodiscard]] virtual std::uint64_t ResourceMutationGeneration() const noexcept { return 0; }
    [[nodiscard]] virtual std::uint64_t WindowVisibilityGeneration() const noexcept { return 0; }
    [[nodiscard]] virtual bool Release(
        const std::shared_ptr<PluginScope>& scope, UiResourceHandle handle) noexcept = 0;
};

// These defaults keep a malformed image from turning a worker request into an
// unbounded allocation. Callers can lower them for a particular resource class.
inline constexpr std::size_t kDefaultUiResourceEncodedByteLimit = 32U * 1024U * 1024U;
inline constexpr std::size_t kDefaultUiResourceDecodedByteLimit = 256U * 1024U * 1024U;
inline constexpr std::uint32_t kDefaultUiResourceImageDimensionLimit = 16384U;

enum class UiResourceDecodeError : std::uint8_t {
    None,
    InvalidArgument,
    PathUnavailable,
    NotRegularFile,
    ReparsePoint,
    SizeLimitExceeded,
    IoFailure,
    OutOfMemory,
    ComInitializationFailed,
    UnsupportedImage,
    InvalidImage,
    ImageLimitExceeded,
    DecodeFailure,
};

// native_error is a Win32 error for file operations and an HRESULT bit pattern
// for WIC/COM operations. It is zero when no native status is available.
struct UiResourceReadResult final {
    UiResourceDecodeError error{UiResourceDecodeError::None};
    std::uint32_t native_error{};
    std::vector<std::uint8_t> bytes;

    [[nodiscard]] bool Ok() const noexcept { return error == UiResourceDecodeError::None; }
    [[nodiscard]] explicit operator bool() const noexcept { return Ok(); }
};

struct UiRgba8Image final {
    std::uint32_t width{};
    std::uint32_t height{};
    std::vector<std::uint8_t> pixels;
};

struct UiImageDecodeLimits final {
    std::size_t maximum_encoded_bytes{kDefaultUiResourceEncodedByteLimit};
    std::size_t maximum_decoded_bytes{kDefaultUiResourceDecodedByteLimit};
    std::uint32_t maximum_width{kDefaultUiResourceImageDimensionLimit};
    std::uint32_t maximum_height{kDefaultUiResourceImageDimensionLimit};
};

struct UiImageDecodeResult final {
    UiResourceDecodeError error{UiResourceDecodeError::None};
    std::uint32_t native_error{};
    UiRgba8Image image;

    [[nodiscard]] bool Ok() const noexcept { return error == UiResourceDecodeError::None; }
    [[nodiscard]] explicit operator bool() const noexcept { return Ok(); }
};

// A Worker can use this hook to reserve host-owned staging capacity after a
// file/image size has been validated but before the corresponding heap buffer
// is allocated. It is intentionally a noexcept C-style callback so decoder
// failure paths remain allocation-free.
using UiResourceAllocationAdmissionCallback = bool (*)(
    void* user, std::size_t byte_count) noexcept;

struct UiResourceAllocationAdmission final {
    void* user{};
    UiResourceAllocationAdmissionCallback reserve{};

    [[nodiscard]] bool Reserve(const std::size_t byte_count) const noexcept {
        return reserve == nullptr || reserve(user, byte_count);
    }
};


// A themed background or sticker draw. The rectangle is in absolute screen
// space; the source rectangle is normalized image space, and rotation is
// clockwise in degrees around the rectangle centre. A flipped source rectangle
// (uv1 below uv0) is valid and must be honoured.
struct UiTextureDrawRequest final {
    float x{};
    float y{};
    float width{};
    float height{};
    float rotation_degrees{};
    float uv0_x{};
    float uv0_y{};
    float uv1_x{1.0f};
    float uv1_y{1.0f};
    std::uint32_t tint_rgba{0xffffffffU};
    // Radius of the corners cut from the rectangle. The shell's wallpaper is the
    // body's own paint, so it has to carry the body's continuous corners; zero
    // leaves the rectangle square. Ignored while the rectangle is rotated.
    float rounding{};
    // Draw above every ImGui window instead of into the current one. The caller
    // is responsible for clipping the overlay to its own region.
    bool on_top{};
    // Draw behind every ImGui window. Stickers use this so they stay under the
    // shell's labels while still being free to overhang the shell window, which
    // the window's own clip rectangle would otherwise cut off.
    bool behind{};
    // x and y are relative to the main viewport's top left, like the plugin
    // overlay API, instead of absolute ImGui coordinates.
    bool viewport_relative{};
};

// Render-owned bridge for the logical resource registry. Implementations may
// use ImGui and D3D12 internally, but neither type crosses this boundary.
class UiResourceRenderBackend {
public:
    virtual ~UiResourceRenderBackend() = default;

    // Worker ingress. Implementations queue the GPU copy to their Render owner
    // and return scoped, tightly packed pixels without exposing graphics types.
    virtual bool ReadTexture(
        IPluginUiResourceRegistry&, const std::shared_ptr<PluginScope>&,
        UiResourceHandle, std::span<std::uint8_t>) noexcept { return false; }

    virtual bool PushFont(
        IPluginUiResourceRegistry& registry, const std::shared_ptr<PluginScope>& scope,
        UiResourceHandle handle) noexcept = 0;
    virtual bool PopFont() noexcept = 0;
    virtual bool DrawTexture(
        IPluginUiResourceRegistry& registry, const std::shared_ptr<PluginScope>& scope,
        UiResourceHandle handle, float width, float height, std::uint32_t tint_rgba) noexcept = 0;
    // Draws an already-ready texture at an explicit screen rectangle. Used by
    // the host theme layout, which positions images against the shell viewport
    // instead of the current ImGui cursor.
    virtual bool DrawTextureEx(
        IPluginUiResourceRegistry& registry, const std::shared_ptr<PluginScope>& scope,
        UiResourceHandle handle, const UiTextureDrawRequest& request) noexcept = 0;

    // Called before a plugin Draw callback. Font atlas work has to happen
    // before ImGui locks the frame; queued requests without Worker-staged
    // bytes remain queued rather than becoming spuriously ready.
    virtual void PrepareFont(
        IPluginUiResourceRegistry& registry, const std::shared_ptr<PluginScope>& scope,
        UiResourceHandle handle) noexcept = 0;

    // Commit the complete font set together, after every live handle has been
    // prepared. A backend can defer the upload until old frames are retired.
    virtual void CommitFontAtlas(IPluginUiResourceRegistry&) noexcept {}

    // Queued textures have already been decoded to RGBA8 by a Worker. The
    // render bridge records the bounded GPU upload before plugin Draw starts,
    // which lets plugins observe a Ready state without having to issue a
    // speculative draw first.
    virtual void PrepareTexture(
        IPluginUiResourceRegistry& registry, const std::shared_ptr<PluginScope>& scope,
        UiResourceHandle handle) noexcept = 0;

    // Called once per render frame to release backend objects whose scope
    // lease was revoked without another draw call.
    virtual void CollectGarbage(IPluginUiResourceRegistry& registry) noexcept = 0;
    virtual void OnDeviceLost() noexcept = 0;
    virtual bool OnDeviceRebuilt(std::uint64_t device_generation) noexcept = 0;
    // Texture-only hosts leave font requests queued for a capable backend.
    [[nodiscard]] virtual bool SupportsFontAtlas() const noexcept { return true; }
};
struct PluginUiServices final {
    std::shared_ptr<IPluginInputService> input;
    std::shared_ptr<IPluginUiResourceRegistry> resources;
    UiResourceReadResult (*read_bytes)(const std::filesystem::path&, std::size_t, UiResourceAllocationAdmission) noexcept {};
    UiResourceReadResult (*read_handle)(void*, std::size_t, UiResourceAllocationAdmission) noexcept {};
    UiImageDecodeResult (*decode_image)(std::span<const std::uint8_t>, const UiImageDecodeLimits&, UiResourceAllocationAdmission) noexcept {};
};
using PluginUiServicesFactory = std::function<PluginUiServices(HotkeyDispatcher)>;
ABC_NAMESPACE_END
