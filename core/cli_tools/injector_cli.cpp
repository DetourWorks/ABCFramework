#include <abc/cli/injector_cli.hpp>

#include <abc/launcher_config.hpp>

#include <Windows.h>

#include <cctype>
#include <cstdio>
#include <cstdlib>
#include <filesystem>
#include <string>
#include <string_view>
#include <system_error>
#include <vector>

ABC_NAMESPACE_BEGIN
namespace cli {
namespace {

std::string LowerAscii(std::string_view input) {
    std::string out(input);
    for (char& ch : out) ch = static_cast<char>(std::tolower(static_cast<unsigned char>(ch)));
    return out;
}

std::string Narrow(std::wstring_view value) {
    if (value.empty()) return {};
    const int required = WideCharToMultiByte(
        CP_UTF8, 0, value.data(), static_cast<int>(value.size()), nullptr, 0, nullptr, nullptr);
    if (required <= 0) return {};
    std::string result(static_cast<std::size_t>(required), '\0');
    WideCharToMultiByte(
        CP_UTF8, 0, value.data(), static_cast<int>(value.size()), result.data(), required,
        nullptr, nullptr);
    return result;
}

std::wstring Utf8Wide(std::string_view value) {
    if (value.empty()) return {};
    const int required = MultiByteToWideChar(
        CP_UTF8, 0, value.data(), static_cast<int>(value.size()), nullptr, 0);
    if (required <= 0) return {};
    std::wstring result(static_cast<std::size_t>(required), L'\0');
    MultiByteToWideChar(
        CP_UTF8, 0, value.data(), static_cast<int>(value.size()), result.data(), required);
    return result;
}

const char* DeliveryKey(launcher::ManualMapDelivery delivery) noexcept {
    using launcher::ManualMapDelivery;
    switch (delivery) {
    case ManualMapDelivery::RemoteThread: return "remote-thread";
    case ManualMapDelivery::ThreadHijack: return "hijack";
    case ManualMapDelivery::Automatic:
    default: return "auto";
    }
}

bool ParseDelivery(std::wstring_view value, launcher::ManualMapDelivery& output) noexcept {
    using launcher::ManualMapDelivery;
    if (value == L"remote-thread" || value == L"thread") {
        output = ManualMapDelivery::RemoteThread;
        return true;
    }
    if (value == L"hijack") {
        output = ManualMapDelivery::ThreadHijack;
        return true;
    }
    if (value == L"auto" || value == L"automatic") {
        output = ManualMapDelivery::Automatic;
        return true;
    }
    return false;
}

const char* ErrorName(launcher::ManualMapError error) noexcept {
    using launcher::ManualMapError;
    switch (error) {
    case ManualMapError::None: return "none";
    case ManualMapError::ProcessLaunchFailure: return "process-launch-failure";
    case ManualMapError::ProcessControlFailure: return "process-control-failure";
    case ManualMapError::ProcessUnavailable: return "process-unavailable";
    case ManualMapError::AccessDenied: return "access-denied";
    case ManualMapError::DifferentUser: return "different-user";
    case ManualMapError::IncompatibleArchitecture: return "incompatible-architecture";
    case ManualMapError::ImageUnavailable: return "image-unavailable";
    case ManualMapError::ImageInvalid: return "image-invalid";
    case ManualMapError::AlreadyAttached: return "already-attached";
    case ManualMapError::DependencyFailure: return "dependency-failure";
    case ManualMapError::AllocationFailure: return "allocation-failure";
    case ManualMapError::WriteFailure: return "write-failure";
    case ManualMapError::ProtectionFailure: return "protection-failure";
    case ManualMapError::BootstrapFailure: return "bootstrap-failure";
    case ManualMapError::Timeout: return "timeout";
    default: return "unknown";
    }
}

std::filesystem::path DefaultCorePath(
    const std::wstring& runtime_dir_name, const std::wstring& core_dll_name) {
    std::wstring buffer(32768, L'\0');
    const DWORD length = GetModuleFileNameW(nullptr, buffer.data(), static_cast<DWORD>(buffer.size()));
    if (length == 0 || length >= buffer.size()) return {};
    buffer.resize(length);
    const auto directory = std::filesystem::path(buffer).parent_path();
    const auto nested = directory / runtime_dir_name / core_dll_name;
    std::error_code error;
    if (std::filesystem::is_regular_file(nested, error) && !error) return nested;
    return directory / core_dll_name;
}

}  // namespace

int RunInjectorCli(int argc, wchar_t** argv, const InjectorCliSpec& spec) {
    const std::string tool = spec.tool_name.empty()
        ? (LowerAscii(ABC_BRAND_PASCAL) + "-inject") : spec.tool_name;
    const std::wstring target_exe = spec.target_executable.empty()
        ? std::wstring(ABC_LAUNCHER_GAME_EXECUTABLE_W) : spec.target_executable;
    const std::wstring runtime_dir_name = spec.runtime_directory_name.empty()
        ? Utf8Wide(ABC_BRAND_PASCAL) : spec.runtime_directory_name;
    const std::wstring core_dll_name = spec.core_dll_name.empty()
        ? std::wstring(ABC_BRAND_CORE_DLL_W) : spec.core_dll_name;

    const auto usage = [&]() {
        std::printf(
            "usage: %s --pid <pid> [--core <path>] [--runtime-root <path>] [--logs <path>]\n"
            "                      [--timeout <seconds>] [--delivery <remote-thread|hijack|auto>]\n"
            "       %s --list\n"
            "example: %s --pid 1234\n",
            tool.c_str(), tool.c_str(), tool.c_str());
    };

    DWORD process_id{};
    std::filesystem::path core_path;
    std::filesystem::path runtime_root;
    std::filesystem::path log_directory;
    std::chrono::seconds timeout = spec.default_timeout;
    launcher::ManualMapDelivery delivery = spec.default_delivery;
    bool list{};
    bool valid{true};

    std::vector<std::wstring> arguments(argv, argv + argc);
    for (std::size_t index = 1; index < arguments.size(); ++index) {
        const std::wstring& argument = arguments[index];
        const auto next = [&arguments, &index]() -> std::wstring {
            return index + 1 < arguments.size() ? arguments[++index] : std::wstring{};
        };
        if (argument == L"--pid") {
            process_id = static_cast<DWORD>(std::wcstoul(next().c_str(), nullptr, 10));
        } else if (argument == L"--core") {
            core_path = next();
        } else if (argument == L"--runtime-root") {
            runtime_root = next();
        } else if (argument == L"--logs") {
            log_directory = next();
        } else if (argument == L"--timeout") {
            timeout = std::chrono::seconds(std::wcstol(next().c_str(), nullptr, 10));
        } else if (argument == L"--delivery") {
            if (!ParseDelivery(next(), delivery)) {
                std::printf("[x] unknown delivery method\n");
                valid = false;
            }
        } else if (argument == L"--list") {
            list = true;
        } else if (argument == L"--help" || argument == L"-h") {
            usage();
            return 0;
        } else {
            std::printf("[x] unknown argument: %s\n", Narrow(argument).c_str());
            valid = false;
        }
    }

    if (!valid) {
        usage();
        return 1;
    }
    if (list) {
        const auto processes = launcher::EnumerateAttachableProcesses(target_exe);
        if (processes.empty()) {
            std::printf("[i] no %s process is running\n", Narrow(target_exe).c_str());
            return 0;
        }
        for (const auto& process : processes) {
            std::printf(
                "%6lu  %-16s  %s  %s\n", process.process_id,
                Narrow(process.executable_name).c_str(),
                process.Compatible() ? "attachable" : "not-attachable",
                Narrow(process.executable_path.wstring()).c_str());
            if (!process.Compatible()) {
                std::printf(
                    "        owner=%s x64=%s error=%lu\n",
                    process.owned_by_current_user ? "this-user" : "other-user",
                    process.x64 ? "yes" : "no", process.inspection_error);
            }
        }
        return 0;
    }
    if (process_id == 0) {
        std::printf("[x] --pid is required\n");
        usage();
        return 1;
    }
    if (core_path.empty()) core_path = DefaultCorePath(runtime_dir_name, core_dll_name);
    if (core_path.empty()) {
        std::printf("[x] the runtime core path could not be resolved; pass --core\n");
        return 1;
    }

    launcher::ManualMapOptions mapping;
    mapping.process_id = process_id;
    mapping.core_path = core_path;
    mapping.runtime_root = runtime_root;
    mapping.log_directory = log_directory;
    mapping.timeout = std::chrono::duration_cast<std::chrono::milliseconds>(timeout);
#if ABC_MANUAL_MAP_COMPATIBILITY
    static_cast<void>(DeliveryKey(delivery));
    std::printf(
        "injecting %s into pid %lu\n", Narrow(mapping.core_path.wstring()).c_str(), process_id);
    const auto result = launcher::ManualMapRuntimeCore(mapping);
#else
    mapping.delivery = delivery;
    std::printf(
        "injecting %s into pid %lu (delivery %s)\n", Narrow(mapping.core_path.wstring()).c_str(),
        process_id, DeliveryKey(delivery));
    const auto result = launcher::AttachToRunningProcess(mapping);
#endif
    std::printf(
        "error=%s win32=%lu runtime=%lu remote_image=0x%llX\n", ErrorName(result.error),
        result.win32_error, result.runtime_start_error,
        static_cast<unsigned long long>(result.remote_image));
    std::printf("message=%s\n", result.message.c_str());
    return result.Ok() ? 0 : 2;
}

}  // namespace cli
ABC_NAMESPACE_END
