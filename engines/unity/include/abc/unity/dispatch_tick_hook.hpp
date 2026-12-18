#pragma once
#include <abc/hook_manager.hpp>
#include <cstdint>
#include <filesystem>
#include <functional>
#include <memory>
#include <string>

ABC_NAMESPACE_BEGIN
namespace unity {



// Drives a callback after the verified static IL2CPP frame dispatcher.
class DispatchTickHook {
public:
    using Callback = std::function<void(double)>;

    DispatchTickHook(std::filesystem::path profile_path, std::string method_key,
                     Callback callback, std::shared_ptr<HookManager> hooks = {},
                     std::string label = "unity-frame-dispatch");
    virtual ~DispatchTickHook();

    DispatchTickHook(const DispatchTickHook&) = delete;
    DispatchTickHook& operator=(const DispatchTickHook&) = delete;

    // Loads the profile, resolves the dispatcher, and installs the hook.  Returns false --
    // with a reason in `LastError()` -- when the profile is missing, the method cannot be
    // resolved or verified, or MinHook refuses.  Never throws.
    [[nodiscard]] virtual bool Start() noexcept;
    virtual void Stop() noexcept;
    [[nodiscard]] bool Started() const noexcept;
    [[nodiscard]] virtual const std::string& LastError() const noexcept;

    // Frames observed since `Start()`.  The host's `pump.gameUpdateCalls` already counts these;
    // this is here so a failing install can be told apart from a callback that fires and does
    // nothing.
    [[nodiscard]] std::uint64_t TickCount() const noexcept;

    // Where the dispatcher was resolved from ("metadata" / "profile"), the address, and the
    // build id the profile named.  Diagnostics, and empty before `Start()`.
    [[nodiscard]] const std::string& ResolutionHow() const noexcept;
    [[nodiscard]] std::uintptr_t ResolutionAddress() const noexcept;
    [[nodiscard]] const std::string& BuildId() const noexcept;

    // The profile method key this class resolves.  Public so a caller can log it without
    // repeating the string.
    [[nodiscard]] const char* MethodKey() const noexcept;

protected:
    // The callback this clock was constructed with.  Exposed to derived stand-ins so a test can
    // drive exactly the callback the adapter built, rather than inventing one of its own -- the
    // object under test is the adapter's wiring, and a test-supplied callback would not test it.
    [[nodiscard]] const Callback& InstalledCallback() const noexcept;

private:
    class Impl;
    std::unique_ptr<Impl> impl_;
};

} // namespace unity
ABC_NAMESPACE_END
