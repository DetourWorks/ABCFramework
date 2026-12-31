#include <abc/cli/diagnostic_cli.hpp>

#include <abc/brand_config.hpp>
#include <abc/launcher_config.hpp>

#include <Windows.h>

#include <algorithm>
#include <array>
#include <cctype>
#include <cerrno>
#include <iostream>
#include <limits>
#include <optional>
#include <sstream>
#include <string>
#include <string_view>

ABC_NAMESPACE_BEGIN
namespace cli {
namespace {

constexpr std::size_t kMaximumRequestBytes = 64U * 1024U;
constexpr std::size_t kResponseChunkBytes = 64U * 1024U;

std::string LowerAscii(std::string_view input) {
    std::string out(input);
    for (char& ch : out) {
        ch = static_cast<char>(std::tolower(static_cast<unsigned char>(ch)));
    }
    return out;
}

std::optional<std::string> Utf8(std::wstring_view value) {
    if (value.empty()) return std::string{};
    if (value.size() > static_cast<std::size_t>((std::numeric_limits<int>::max)())) {
        return std::nullopt;
    }
    const int length = WideCharToMultiByte(
        CP_UTF8, WC_ERR_INVALID_CHARS, value.data(), static_cast<int>(value.size()),
        nullptr, 0, nullptr, nullptr);
    if (length <= 0) return std::nullopt;
    std::string output(static_cast<std::size_t>(length), '\0');
    if (WideCharToMultiByte(
            CP_UTF8, WC_ERR_INVALID_CHARS, value.data(), static_cast<int>(value.size()),
            output.data(), length, nullptr, nullptr) != length) {
        return std::nullopt;
    }
    return output;
}

std::wstring Utf8Wide(std::string_view value) {
    if (value.empty()) return {};
    const int length = MultiByteToWideChar(
        CP_UTF8, MB_ERR_INVALID_CHARS, value.data(), static_cast<int>(value.size()),
        nullptr, 0);
    if (length <= 0) return {};
    std::wstring output(static_cast<std::size_t>(length), L'\0');
    if (MultiByteToWideChar(
            CP_UTF8, MB_ERR_INVALID_CHARS, value.data(), static_cast<int>(value.size()),
            output.data(), length) != length) {
        return {};
    }
    return output;
}

std::string BuildUsage(const DiagnosticCliSpec& spec, const std::string& tool,
                       const std::string& brand, const std::string& pipe_prefix_utf8,
                       const std::string& game_exe) {
    const std::string lower_brand = LowerAscii(brand);
    std::ostringstream out;
    out << tool << " - one-shot client for the " << brand << " runtime diagnostics pipe\n\n"
        << "usage:\n"
        << "  " << tool << " --pid <pid> <command> [arguments...]\n"
        << "  " << tool << " --help\n\n"
        << "output contract:\n"
        << "  stdout carries exactly one line: the UTF-8 JSON reply of the runtime.\n"
        << "  Always parse stdout as JSON and branch on \"ok\". stderr carries client-side failures only.\n"
        << "  Arguments are joined with single spaces; line breaks are rejected and requests may not exceed 64 KiB.\n\n"
        << "target:\n"
        << "  --pid <pid>   PID of the game process hosting the " << brand << " runtime";
    if (!game_exe.empty()) out << ", usually " << game_exe;
    out << ".\n"
        << "                The pipe is \\\\.\\pipe\\LOCAL\\" << pipe_prefix_utf8 << "-<pid>.\n\n"
        << "commands:\n"
        << "  discovery:   ping, help, status, modules, sections <module|.>, regions <module|.>\n"
        << "  signatures:  scan <module|.> <section> <pattern>, xrefs <module|.> <target>\n";
    if (spec.include_ue_commands) {
        out << "  unreal:      ue [status|refresh|actors|objects|functions|fname|ftext ...]\n";
    }
    if (spec.include_pak_commands) {
        out << "  pak mods:    pak [status|performance|reload|mount|release|unmountall|prime ...]\n";
    }
    if (!spec.extra_commands_help.empty()) {
        out << spec.extra_commands_help;
        if (spec.extra_commands_help.back() != '\n') out << '\n';
    }
    out << "  memory read: read <addr> <size>, chain <base> [off...], ptr <addr>, rip <ins> <disp> <len>, f32/f64 <addr> [n], snapshot [file]\n"
        << "  memory mut:  write <addr> <hex>, patch <addr> <hex>, protect <addr> <size> <prot>, alloc <size> [prot], free <addr>\n\n"
        << "exit codes:\n"
        << "  0  runtime answered (check JSON \"ok\")\n"
        << "  2  client-side usage error\n"
        << "  3  pipe connection failed (2=not found, 5=access denied, 231=busy)\n"
        << "  4  pipe configuration or write failed\n"
        << "  5  response read or stdout failed\n";
    static_cast<void>(lower_brand);
    return out.str();
}

bool WriteRequest(HANDLE pipe, std::string_view request, DWORD& error) {
    const DWORD request_size = static_cast<DWORD>(request.size());
    DWORD written{};
    if (WriteFile(pipe, request.data(), request_size, &written, nullptr) == FALSE) {
        error = GetLastError();
        return false;
    }
    if (written != request_size) {
        error = ERROR_WRITE_FAULT;
        return false;
    }
    error = ERROR_SUCCESS;
    return true;
}

bool WriteResponseChunk(const char* data, DWORD size) {
    if (size == 0) return true;
    std::cout.write(data, size);
    return static_cast<bool>(std::cout);
}

}  // namespace

int RunDiagnosticCli(int argc, wchar_t** argv, const DiagnosticCliSpec& spec) {
    const std::string brand = spec.brand_name.empty() ? std::string(ABC_BRAND_PASCAL) : spec.brand_name;
    const std::string tool = spec.tool_name.empty() ? (LowerAscii(brand) + "-cli") : spec.tool_name;
    const std::wstring pipe_prefix = spec.pipe_prefix.empty() ? Utf8Wide(brand) : spec.pipe_prefix;
    const std::string pipe_prefix_utf8 = Utf8(pipe_prefix).value_or(brand);
    const std::string game_exe = spec.game_executable.empty()
        ? std::string(ABC_LAUNCHER_GAME_EXECUTABLE_A) : spec.game_executable;
    const std::string usage = !spec.usage_override.empty()
        ? spec.usage_override
        : BuildUsage(spec, tool, brand, pipe_prefix_utf8, game_exe);

    if (argc >= 2) {
        const std::wstring_view first(argv[1]);
        if (first == L"--help" || first == L"-h" || first == L"/?" || first == L"help") {
            std::cout << usage;
            return 0;
        }
    }
    if (argc < 4 || std::wstring_view(argv[1]) != L"--pid") {
        std::cerr << usage;
        return 2;
    }
    const std::wstring_view pid_text(argv[2]);
    if (pid_text.empty() || !std::all_of(pid_text.begin(), pid_text.end(),
            [](wchar_t ch) { return ch >= L'0' && ch <= L'9'; })) {
        std::cerr << usage;
        return 2;
    }
    errno = 0;
    wchar_t* end{};
    const unsigned long pid = wcstoul(argv[2], &end, 10);
    if (pid == 0 || errno == ERANGE || end == argv[2] || *end != L'\0') {
        std::cerr << usage;
        return 2;
    }

    std::string request;
    for (int index = 3; index < argc; ++index) {
        const auto argument = Utf8(argv[index]);
        if (!argument) {
            std::cerr << "argument cannot be encoded as UTF-8\n";
            return 2;
        }
        if (argument->find_first_of("\r\n") != std::string::npos) {
            std::cerr << "arguments must not contain line breaks\n";
            return 2;
        }
        const bool quote_pak_argument = std::wstring_view(argv[3]) == L"pak" && index >= 5 &&
            argument->find_first_of(" \t") != std::string::npos;
        if (quote_pak_argument && argument->find('"') != std::string::npos) {
            std::cerr << "quoted pak arguments must not contain a quote\n";
            return 2;
        }
        const auto encoded = quote_pak_argument ? '"' + *argument + '"' : *argument;
        const std::size_t separator = request.empty() ? 0U : 1U;
        const std::size_t maximum_command_bytes = kMaximumRequestBytes - 1U;
        if (request.size() > maximum_command_bytes - separator ||
            encoded.size() > maximum_command_bytes - request.size() - separator) {
            std::cerr << "request exceeds the 64 KiB diagnostics pipe limit\n";
            return 2;
        }
        if (separator != 0) request.push_back(' ');
        request += encoded;
    }
    if (request.empty()) {
        std::cerr << usage;
        return 2;
    }
    request.push_back('\n');

    std::wstring pipe_name;
    if (spec.resolve_pipe_name) {
        DWORD resolve_error = ERROR_SUCCESS;
        pipe_name = spec.resolve_pipe_name(static_cast<DWORD>(pid), resolve_error);
        if (pipe_name.empty()) {
            std::cerr << "process query failed: " << resolve_error << '\n';
            if (resolve_error == ERROR_ACCESS_DENIED) {
                std::cerr << "hint: access denied; the target process belongs to a higher integrity "
                             "level, or to another Windows user\n";
            }
            return 3;
        }
    } else {
        pipe_name = L"\\\\.\\pipe\\LOCAL\\" + pipe_prefix + L"-" + std::to_wstring(pid);
    }
    const std::string pipe_name_utf8 = Utf8(pipe_name).value_or(std::string{});
    HANDLE pipe = INVALID_HANDLE_VALUE;
    DWORD pipe_error = ERROR_FILE_NOT_FOUND;
    for (int attempt = 0; attempt < 50; ++attempt) {
        pipe = CreateFileW(
            pipe_name.c_str(), GENERIC_READ | GENERIC_WRITE, 0, nullptr, OPEN_EXISTING,
            SECURITY_SQOS_PRESENT | SECURITY_ANONYMOUS, nullptr);
        if (pipe != INVALID_HANDLE_VALUE) break;
        pipe_error = GetLastError();
        if (pipe_error == ERROR_PIPE_BUSY) {
            static_cast<void>(WaitNamedPipeW(pipe_name.c_str(), 100));
        } else if (pipe_error == ERROR_FILE_NOT_FOUND) {
            Sleep(100);
        } else {
            break;
        }
    }
    if (pipe == INVALID_HANDLE_VALUE) {
        std::cerr << "pipe connection failed: " << pipe_error << " (" << pipe_name_utf8 << ")\n";
        if (pipe_error == ERROR_FILE_NOT_FOUND) {
            std::cerr << "hint: no diagnostics pipe for that PID; confirm the PID is the running "
                         "game process and that the " << brand << " runtime is loaded\n";
        } else if (pipe_error == ERROR_ACCESS_DENIED) {
            std::cerr << "hint: access denied; the pipe belongs to a runtime of a higher integrity "
                         "level, or to another Windows user\n";
        }
        return 3;
    }

    ULONG server_pid = 0;
    if (GetNamedPipeServerProcessId(pipe, &server_pid) == FALSE || server_pid != pid) {
        std::cerr << "pipe server PID mismatch: expected=" << pid << " actual=" << server_pid << '\n';
        CloseHandle(pipe);
        return 3;
    }

    DWORD read_mode = PIPE_READMODE_MESSAGE;
    const BOOL mode_configured = SetNamedPipeHandleState(pipe, &read_mode, nullptr, nullptr);
    const DWORD mode_error = mode_configured != FALSE ? ERROR_SUCCESS : GetLastError();
    if (mode_configured == FALSE && mode_error != ERROR_INVALID_PARAMETER) {
        std::cerr << "pipe read-mode configuration failed: " << mode_error << '\n';
        CloseHandle(pipe);
        return 4;
    }

    DWORD write_error{};
    if (!WriteRequest(pipe, request, write_error)) {
        std::cerr << "pipe write failed: " << write_error << '\n';
        CloseHandle(pipe);
        return 4;
    }

    std::array<char, kResponseChunkBytes> buffer{};
    bool received_response{};
    for (;;) {
        DWORD read{};
        const BOOL read_succeeded = ReadFile(
            pipe, buffer.data(), static_cast<DWORD>(buffer.size()), &read, nullptr);
        const DWORD read_error = read_succeeded != FALSE ? ERROR_SUCCESS : GetLastError();
        if (!WriteResponseChunk(buffer.data(), read)) {
            std::cerr << "stdout write failed\n";
            CloseHandle(pipe);
            return 5;
        }
        received_response = received_response || read != 0;
        if (read_succeeded != FALSE) {
            if (read == 0) break;
            continue;
        }
        if (read_error == ERROR_MORE_DATA && read != 0) continue;
        if (read_error == ERROR_BROKEN_PIPE || read_error == ERROR_NO_DATA ||
            read_error == ERROR_PIPE_NOT_CONNECTED) {
            break;
        }
        std::cerr << "pipe read failed: " << read_error << '\n';
        CloseHandle(pipe);
        return 5;
    }
    CloseHandle(pipe);
    if (!received_response) {
        std::cerr << "pipe closed before returning a response\n";
        return 5;
    }
    return std::cout ? 0 : 5;
}

}  // namespace cli
ABC_NAMESPACE_END
