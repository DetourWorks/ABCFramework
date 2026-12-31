#include <abc/cli/inspect_cli.hpp>

#include <Windows.h>

#include <cctype>
#include <cerrno>
#include <cmath>
#include <cstdint>
#include <cwctype>
#include <limits>
#include <iomanip>
#include <iostream>
#include <sstream>
#include <string>
#include <string_view>
#include <vector>

ABC_NAMESPACE_BEGIN
namespace cli {
namespace {

std::string LowerAscii(std::string_view input) {
    std::string out(input);
    for (char& ch : out) ch = static_cast<char>(std::tolower(static_cast<unsigned char>(ch)));
    return out;
}

std::uint64_t ParseInteger(const wchar_t* text, bool& valid) {
    valid = false;
    if (text == nullptr || text[0] == L'\0') return 0;
    if (text[0] == L'+' || text[0] == L'-' || std::iswspace(text[0]) != 0) return 0;
    errno = 0;
    wchar_t* end{};
    const auto value = _wcstoui64(text, &end, 0);
    valid = errno != ERANGE && end != text && *end == L'\0';
    return value;
}

std::string Hex(std::uint64_t value) {
    std::ostringstream output;
    output << "0x" << std::uppercase << std::hex << value;
    return output.str();
}

bool Read(HANDLE process, std::uint64_t address, void* output, std::size_t size) {
    SIZE_T read{};
    return ReadProcessMemory(
               process, reinterpret_cast<const void*>(address), output, size, &read) != FALSE &&
           read == size;
}

void PrintUsage(const std::string& tool) {
    std::cerr << "usage:\n"
              << "  " << tool << " --pid PID read ADDRESS SIZE\n"
              << "  " << tool << " --pid PID rip INSTRUCTION DISP_OFFSET INSTRUCTION_SIZE\n"
              << "  " << tool << " --pid PID ptr ADDRESS\n"
              << "  " << tool << " --pid PID f32 ADDRESS COUNT\n";
}

}  // namespace

int RunInspectCli(int argc, wchar_t** argv, const InspectCliSpec& spec) {
    const std::string tool = spec.tool_name.empty()
        ? (LowerAscii(ABC_BRAND_PASCAL) + "-inspect") : spec.tool_name;
    if (argc < 5 || std::wstring_view(argv[1]) != L"--pid") {
        PrintUsage(tool);
        return 2;
    }
    bool valid{};
    const auto pid_value = ParseInteger(argv[2], valid);
    if (!valid || pid_value == 0 || pid_value > MAXDWORD) return 2;

    const HANDLE process = OpenProcess(
        PROCESS_QUERY_LIMITED_INFORMATION | PROCESS_VM_READ, FALSE,
        static_cast<DWORD>(pid_value));
    if (process == nullptr) {
        std::cerr << "OpenProcess failed: " << GetLastError() << '\n';
        return 3;
    }

    const std::wstring_view command = argv[3];
    const auto address = ParseInteger(argv[4], valid);
    if (!valid) {
        CloseHandle(process);
        return 2;
    }

    int result = 0;
    if (command == L"read" && argc == 6) {
        const auto size = ParseInteger(argv[5], valid);
        if (!valid || size == 0 || size > 4096) {
            result = 2;
        } else {
            std::vector<std::uint8_t> bytes(static_cast<std::size_t>(size));
            if (!Read(process, address, bytes.data(), bytes.size())) {
                std::cerr << "ReadProcessMemory failed: " << GetLastError() << '\n';
                result = 4;
            } else {
                std::ostringstream hex;
                hex << std::hex << std::setfill('0');
                for (std::size_t i = 0; i < bytes.size(); ++i) {
                    if (i != 0) hex << ' ';
                    hex << std::setw(2) << static_cast<unsigned>(bytes[i]);
                }
                std::cout << "{\"ok\":true,\"address\":\"" << Hex(address)
                          << "\",\"bytes\":\"" << hex.str() << "\"}\n";
            }
        }
    } else if (command == L"rip" && argc == 7) {
        const auto disp_offset = ParseInteger(argv[5], valid);
        bool size_valid{};
        const auto ins_size = ParseInteger(argv[6], size_valid);
        std::int32_t disp{};
        if (!valid || !size_valid || disp_offset > 32 || ins_size > 32 ||
            address > (std::numeric_limits<std::uint64_t>::max)() - disp_offset ||
            address > (std::numeric_limits<std::uint64_t>::max)() - ins_size) {
            result = 2;
        } else if (!Read(process, address + disp_offset, &disp, sizeof(disp))) {
            std::cerr << "ReadProcessMemory failed: " << GetLastError() << '\n';
            result = 4;
        } else {
            const std::uint64_t next_rip = address + ins_size;
            const std::int64_t signed_disp = static_cast<std::int64_t>(disp);
            if ((signed_disp < 0 && next_rip < static_cast<std::uint64_t>(-signed_disp)) ||
                (signed_disp > 0 && next_rip > (std::numeric_limits<std::uint64_t>::max)() - static_cast<std::uint64_t>(signed_disp))) {
                result = 2;
            } else {
                const auto target = static_cast<std::uint64_t>(next_rip + static_cast<std::uint64_t>(signed_disp));
                std::uint64_t pointer{};
                const bool has_pointer = Read(process, target, &pointer, sizeof(pointer));
                std::cout << "{\"ok\":true,\"instruction\":\"" << Hex(address)
                          << "\",\"displacement\":" << disp
                          << ",\"target\":\"" << Hex(target) << "\"";
                if (has_pointer) std::cout << ",\"pointer\":\"" << Hex(pointer) << "\"";
                std::cout << "}\n";
            }
        }
    } else if (command == L"ptr" && argc == 5) {
        std::uint64_t pointer{};
        if (!Read(process, address, &pointer, sizeof(pointer))) {
            std::cerr << "ReadProcessMemory failed: " << GetLastError() << '\n';
            result = 4;
        } else {
            std::cout << "{\"ok\":true,\"address\":\"" << Hex(address)
                      << "\",\"pointer\":\"" << Hex(pointer) << "\"}\n";
        }
    } else if (command == L"f32" && argc == 6) {
        const auto count = ParseInteger(argv[5], valid);
        if (!valid || count == 0 || count > 256) {
            result = 2;
        } else {
            std::vector<float> values(static_cast<std::size_t>(count));
            if (!Read(process, address, values.data(), values.size() * sizeof(float))) {
                std::cerr << "ReadProcessMemory failed: " << GetLastError() << '\n';
                result = 4;
            } else {
                std::cout << "{\"ok\":true,\"address\":\"" << Hex(address) << "\",\"values\":[";
                for (std::size_t i = 0; i < values.size(); ++i) {
                    if (i != 0) std::cout << ',';
                    if (std::isfinite(values[i])) {
                        std::cout << std::setprecision(9) << values[i];
                    } else {
                        std::cout << "null";
                    }
                }
                std::cout << "]}\n";
            }
        }
    } else {
        PrintUsage(tool);
        result = 2;
    }

    CloseHandle(process);
    return result;
}

}  // namespace cli
ABC_NAMESPACE_END
