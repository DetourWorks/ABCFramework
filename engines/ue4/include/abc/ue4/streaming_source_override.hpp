#pragma once
#include <abc/ue/streaming_source_override.hpp>

ABC_NAMESPACE_BEGIN
namespace ue4 {
class Ue4StreamingSourceOverride final {
public:
    using Position = ue::UeStreamingSourceOverride::Position;

    explicit Ue4StreamingSourceOverride(std::shared_ptr<HookManager> hooks = {})
        : inner_(std::move(hooks), ue::kUe4Traits) {}

    [[nodiscard]] bool Install(std::uintptr_t controller, std::uintptr_t streaming_source) {
        return inner_.Install(controller, streaming_source);
    }
    void Remove() noexcept { inner_.Remove(); }
    [[nodiscard]] bool Installed() const noexcept { return inner_.Installed(); }
    [[nodiscard]] std::uintptr_t Controller() const noexcept { return inner_.Controller(); }
    void SetOverride(const Position& position, const Position& rotation, bool redirect_rotation,
                     std::chrono::milliseconds duration) {
        inner_.SetOverride(position, rotation, redirect_rotation, duration);
    }
    void ClearOverride() noexcept { inner_.ClearOverride(); }
    [[nodiscard]] bool Active() const noexcept { return inner_.Active(); }
    [[nodiscard]] std::chrono::milliseconds Remaining(
        std::chrono::steady_clock::time_point now) const noexcept {
        return inner_.Remaining(now);
    }
    void Expire(std::chrono::steady_clock::time_point now) noexcept { inner_.Expire(now); }

private:
    ue::UeStreamingSourceOverride inner_;
};
}  // namespace ue4
ABC_NAMESPACE_END
