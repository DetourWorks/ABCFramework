#pragma once

#include <abc/brand_config.hpp>

#include <Windows.h>

#include <string>
#include <string_view>

ABC_NAMESPACE_BEGIN

// Process-scoped named mutex preventing two manual-mapped <Brand>.Core.dll
// images from attaching to the same game process simultaneously.
class CoreInstanceClaim final {
public:
    CoreInstanceClaim() = default;
    ~CoreInstanceClaim() { Release(); }

    CoreInstanceClaim(const CoreInstanceClaim&) = delete;
    CoreInstanceClaim& operator=(const CoreInstanceClaim&) = delete;

    [[nodiscard]] bool Acquire(DWORD* win32_error = nullptr) noexcept {
        if (handle_ != nullptr) return true;
        const std::string_view brand(ABC_BRAND_PASCAL);
        std::wstring wide_brand;
        wide_brand.reserve(brand.size());
        for (const char ch : brand) wide_brand.push_back(static_cast<wchar_t>(static_cast<unsigned char>(ch)));
        const std::wstring name =
            L"Local\\" + wide_brand + L".Core.Instance." + std::to_wstring(GetCurrentProcessId());
        HANDLE mutex = CreateMutexW(nullptr, FALSE, name.c_str());
        const DWORD last_error = GetLastError();
        if (mutex == nullptr) {
            if (win32_error != nullptr) *win32_error = last_error;
            return false;
        }
        if (last_error == ERROR_ALREADY_EXISTS) {
            CloseHandle(mutex);
            if (win32_error != nullptr) *win32_error = ERROR_ALREADY_EXISTS;
            return false;
        }
        handle_ = mutex;
        if (win32_error != nullptr) *win32_error = ERROR_SUCCESS;
        return true;
    }

    void Release() noexcept {
        if (handle_ != nullptr) {
            CloseHandle(handle_);
            handle_ = nullptr;
        }
    }

    [[nodiscard]] bool Held() const noexcept { return handle_ != nullptr; }

private:
    HANDLE handle_{};
};

ABC_NAMESPACE_END
