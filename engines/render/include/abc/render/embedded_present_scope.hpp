#pragma once
#include <abc/brand_config.hpp>

#include <abc/thread_local_value.hpp>

ABC_NAMESPACE_BEGIN
namespace render {

// One scope covers both Present entry points and the call to the next hook.
// A proxy may forward Present -> Present1 -> native Present; none of those
// nested calls may render a second overlay or tear down the outer frame.
class EmbeddedPresentScope final {
  public:
    explicit EmbeddedPresentScope(ThreadLocalScalar<bool> &active) noexcept
        : active_(active), outermost_(!active.Get()) {
        if (outermost_)
            active_.Set(true);
    }
    ~EmbeddedPresentScope() {
        if (outermost_)
            active_.Set(false);
    }
    EmbeddedPresentScope(const EmbeddedPresentScope &) = delete;
    EmbeddedPresentScope &operator=(const EmbeddedPresentScope &) = delete;
    [[nodiscard]] bool Outermost() const noexcept {
        return outermost_;
    }

  private:
    ThreadLocalScalar<bool> &active_;
    bool outermost_{};
};

} // namespace render
ABC_NAMESPACE_END
