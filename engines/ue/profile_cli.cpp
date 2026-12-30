#include <abc/ue/profile_cli.hpp>

#include <abc/ue/build_profile.hpp>

#include <Windows.h>

#include <algorithm>
#include <cctype>
#include <filesystem>
#include <iostream>
#include <string>
#include <string_view>

ABC_NAMESPACE_BEGIN
namespace ue {
namespace {

std::string LowerAscii(std::string_view input) {
    std::string out(input);
    for (char& ch : out) ch = static_cast<char>(std::tolower(static_cast<unsigned char>(ch)));
    return out;
}

std::string Utf8(std::wstring_view value) {
    if (value.empty()) return {};
    const int size = WideCharToMultiByte(
        CP_UTF8, WC_ERR_INVALID_CHARS, value.data(), static_cast<int>(value.size()),
        nullptr, 0, nullptr, nullptr);
    if (size <= 0) return {};
    std::string result(static_cast<std::size_t>(size), '\0');
    WideCharToMultiByte(
        CP_UTF8, WC_ERR_INVALID_CHARS, value.data(), static_cast<int>(value.size()),
        result.data(), size, nullptr, nullptr);
    return result;
}

void PrintDiagnostics(const std::vector<ProfileDiagnostic>& diagnostics) {
    for (const auto& diagnostic : diagnostics) {
        std::cerr << diagnostic.source.string() << diagnostic.path << ": "
                  << diagnostic.message << '\n';
    }
}

}  // namespace

int RunUeProfileCli(int argc, wchar_t** argv, const UeProfileCliSpec& spec) {
    const std::string tool = spec.tool_name.empty()
        ? (LowerAscii(ABC_BRAND_PASCAL) + "-profile") : spec.tool_name;
    const std::string default_game = spec.default_game;
    if (argc < 3) {
        std::cerr << "usage: " << tool << " <fingerprint|validate|catalog> <path> [game]\n";
        return 2;
    }
    const std::wstring command = argv[1];
    if (command == L"fingerprint") {
        std::string error;
        const auto fingerprint = FingerprintPeFile(
            argv[2], argc > 3 ? Utf8(argv[3]) : default_game, &error);
        if (!fingerprint) {
            std::cerr << error << '\n';
            return 1;
        }
        std::cout << "{\"game\":\"" << fingerprint->game << "\",\"id\":\""
                  << fingerprint->id << "\",\"module\":\"" << Utf8(fingerprint->module)
                  << "\",\"machine\":" << fingerprint->machine
                  << ",\"timestamp\":" << fingerprint->timestamp
                  << ",\"imageSize\":" << fingerprint->image_size
                  << ",\"textVirtualSize\":" << fingerprint->text_virtual_size
                  << ",\"textSha256\":\"" << fingerprint->text_sha256
                  << "\",\"fileVersion\":\"" << fingerprint->file_version << "\"}\n";
        return 0;
    }
    if (command == L"validate") {
        const auto parsed = LoadBuildProfile(argv[2]);
        PrintDiagnostics(parsed.diagnostics);
        if (!parsed.Ok()) return 1;
        std::cout << "ok game=" << parsed.profile->game
                  << " symbols=" << parsed.profile->symbols.size()
                  << " hash=" << parsed.profile->source_hash << '\n';
        return 0;
    }
    if (command == L"catalog") {
        const std::string game = argc > 3 ? Utf8(argv[3]) : default_game;
        BuildProfileCatalog catalog;
        const auto snapshot = catalog.Scan(argv[2]);
        PrintDiagnostics(snapshot.diagnostics);
        const auto profile = std::ranges::find_if(snapshot.profiles, [&](const auto& candidate) {
            return game.empty() || candidate.game == game;
        });
        std::cout << "game=" << game << " profile="
                  << (profile == snapshot.profiles.end() ? "none" : profile->source.string())
                  << '\n';
        return profile == snapshot.profiles.end() ? 3 : 0;
    }
    std::cerr << "invalid command\n";
    return 2;
}

}  // namespace ue
ABC_NAMESPACE_END
