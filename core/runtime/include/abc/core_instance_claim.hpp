#pragma once
#include <abc/brand_config.hpp>
#include <Windows.h>
#include <string>

ABC_NAMESPACE_BEGIN
// The kernel object arbitrates Core ownership across mapped images in one process.
// RuntimeControl serializes acquisition outside Loader Lock and retains the claim
// across session stops while process-lifetime hooks still belong to the image.
class CoreInstanceClaim final {
public:
    CoreInstanceClaim() = default;
    CoreInstanceClaim(const CoreInstanceClaim&) = delete;
    CoreInstanceClaim& operator=(const CoreInstanceClaim&) = delete;
    ~CoreInstanceClaim() { if (handle_ != nullptr) CloseHandle(handle_); }

    [[nodiscard]] DWORD Acquire() {
        if (handle_ != nullptr) return ERROR_SUCCESS;
        const auto name = ABC_TEXT(ABC_BRAND_CORE_OWNER_PREFIX_W) +
            std::to_wstring(GetCurrentProcessId());
        const HANDLE candidate = CreateMutexW(nullptr, FALSE, name.c_str());
        const DWORD error = GetLastError();
        if (candidate == nullptr) return error;
        if (error == ERROR_ALREADY_EXISTS) {
            CloseHandle(candidate);
            return ERROR_ALREADY_INITIALIZED;
        }
        handle_ = candidate;
        return ERROR_SUCCESS;
    }

    void Release() noexcept {
        if (handle_ != nullptr) {
            CloseHandle(handle_);
            handle_ = nullptr;
        }
    }
private:
    HANDLE handle_{};
};
ABC_NAMESPACE_END
