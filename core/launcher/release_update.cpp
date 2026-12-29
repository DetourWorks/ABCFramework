#include <abc/brand_config.hpp>
#include "abc/launcher/release_update.hpp"
#if ABC_LAUNCHER_ENABLE_PROXY_TOOLS
#include <abc/launcher/proxy_installation.hpp>
#endif

#include "abc/obfuscated_literal.hpp"
#include "abc/process_identity.hpp"

#include "abc/artifact_crypto.hpp"
#include "abc/semver.hpp"

#include <Windows.h>
#include <nlohmann/json.hpp>

#include <algorithm>
#include <iterator>
#include <system_error>
#include <utility>

ABC_NAMESPACE_BEGIN
namespace launcher {
namespace {
using namespace release_metadata;

using Json = nlohmann::json;

// Leftover images of this executable. Scope the prefix to its filename so old images of
// another launcher in the same directory are never touched by mistake.
std::wstring ReplacedImagePrefix() {
#if ABC_LAUNCHER_RELEASE_PROCESS_IMAGE_NAME
    const std::wstring filename = ProcessImagePath().filename().wstring();
    return (filename.empty() ? std::wstring(kLauncherExecutableName) : filename) + L".old-";
#else
    return L"" ABC_BRAND_PASCAL L"Launcher.exe.old-";
#endif
}

// The core beside the launcher. A package without it is not a launcher package, and publishing one
// would replace a working launcher with a tree that cannot start a runtime.
const std::filesystem::path kRuntimeDirName{ABC_TEXT(L"" ABC_BRAND_PASCAL)};
const std::filesystem::path kCorePath =
    kRuntimeDirName / ABC_TEXT(L"" ABC_BRAND_PASCAL L".Core.dll");
const std::filesystem::path kRuntimeIniName{ABC_TEXT(L"" ABC_BRAND_LOWER L".ini")};
const std::filesystem::path kPlatformLogName{ABC_TEXT(L"" ABC_BRAND_LOWER L"-platform.log")};
const std::filesystem::path kLauncherConfigName{ABC_TEXT(L"" ABC_BRAND_PASCAL L"Launcher.json")};

// A package is extracted data, but a link inside it is still a link: following one would let the
// archive write outside the installation. The same test the proxy installer applies to its own
// package, because both are the same kind of input.
bool IsReparsePoint(const std::filesystem::path& path) noexcept {
    const DWORD attributes = GetFileAttributesW(path.c_str());
    return attributes != INVALID_FILE_ATTRIBUTES &&
        (attributes & FILE_ATTRIBUTE_REPARSE_POINT) != 0;
}

bool IsSha256(std::string_view value) noexcept {
    return value.size() == 64 && std::all_of(value.begin(), value.end(), [](const char c) {
        return (c >= '0' && c <= '9') || (c >= 'a' && c <= 'f') || (c >= 'A' && c <= 'F');
    });
}

#if ABC_LAUNCHER_RELEASE_SHARE_LINKS
std::string FindReleaseShareUrl(std::string_view notes, std::string_view prefix,
    std::string_view fallback) {
    constexpr std::string_view share_id_characters{
        "ABCDEFGHIJKLMNOPQRSTUVWXYZabcdefghijklmnopqrstuvwxyz0123456789-_"};
    constexpr std::string_view query_characters{
        "ABCDEFGHIJKLMNOPQRSTUVWXYZabcdefghijklmnopqrstuvwxyz0123456789-._~%?=&+#/"};
    for (std::size_t start = notes.find(prefix); start != std::string_view::npos;
         start = notes.find(prefix, start + prefix.size())) {
        const std::size_t id_start = start + prefix.size();
        std::size_t end = notes.find_first_not_of(share_id_characters, id_start);
        if (end == std::string_view::npos) end = notes.size();
        if (end == id_start) continue;
        // Markdown delimiters and the punctuation surrounding pasted share text are not URL data.
        if (end < notes.size() && notes[end] == '?') {
            end = notes.find_first_not_of(query_characters, end + 1);
            if (end == std::string_view::npos) end = notes.size();
        }
        return std::string(notes.substr(start, end - start));
    }
    return std::string(fallback);
}
#endif

// SemVer tags contain only URL-safe characters except '+', which GitHub may percent-encode.
std::string EncodeVersionPath(std::string_view value) {
    std::string encoded;
    for (const char c : value) {
        if (c == '+') encoded += "%2B";
        else encoded += c;
    }
    return encoded;
}

std::string PathText(const std::filesystem::path& path) {
    const auto text = path.u8string();
    return {reinterpret_cast<const char*>(text.data()), text.size()};
}

// The release tag is the version with the "v" the workflow prepends for tags.
std::string TagToVersion(std::string_view tag) {
    if (tag.starts_with('v') || tag.starts_with('V')) return std::string(tag.substr(1));
    return std::string(tag);
}

bool IsRegularFile(const std::filesystem::path& path) noexcept {
    std::error_code error;
    return std::filesystem::is_regular_file(path, error) && !error;
}

// Files of the installation the package must not overwrite. The launcher configuration is one of
// them, and the runtime subtree keeps the same list the proxy installer does: its ini, repository
// configuration and the state, log and crash directories belong to the user.
bool PreservesReleaseRuntimeFile(const std::filesystem::path& relative) noexcept {
#if ABC_LAUNCHER_ENABLE_PROXY_TOOLS
    return PreservesInstalledRuntimeFile(relative);
#else
    try {
        if (relative == kRuntimeIniName || relative == L"repository.json" ||
            relative == L"plugin-repositories.json" ||
            relative == kPlatformLogName) {
            return true;
        }
        const auto first = relative.begin();
        if (first == relative.end()) return false;
        if (*first == L"assets") {
            const auto second = std::next(first);
            return second != relative.end() && (*second == L"theme" || *second == L"custom");
        }
        return *first == L"config" || *first == L"state" || *first == L"logs" ||
            *first == L"crashes" || *first == L"plugin-state";
    } catch (...) {
        return false;
    }
#endif
}

bool SameName(const std::filesystem::path& left, const std::filesystem::path& right) noexcept {
    return CompareStringOrdinal(left.c_str(), -1, right.c_str(), -1, TRUE) == CSTR_EQUAL;
}

bool PreservesUserFile(const std::filesystem::path& relative) {
    if (SameName(relative, kLauncherConfigName)) return true;
    auto component = relative.begin();
    if (component == relative.end() || !SameName(*component, kRuntimeDirName)) return false;
    // Runtime policy names are lowercase ASCII. Fold only the comparison key,
    // keeping the actual package spelling for all filesystem operations.
    std::filesystem::path inner;
    for (++component; component != relative.end(); ++component) {
        auto name = component->native();
        for (auto& ch : name) {
            if (ch >= L'A' && ch <= L'Z') ch += L'a' - L'A';
        }
        inner /= name;
    }
    return !inner.empty() && PreservesReleaseRuntimeFile(inner);
}

}  // namespace

std::optional<ReleaseInfo> ParseLatestRelease(std::string_view body) {
    if (body.empty()) return std::nullopt;
    try {
        const Json document = Json::parse(body);
        if (!document.is_object()) return std::nullopt;
        const auto tag = document.find("tag_name");
        if (tag == document.end() || !tag->is_string()) return std::nullopt;
        ReleaseInfo release;
        release.tag = tag->get<std::string>();
        if (release.tag.empty()) return std::nullopt;
        release.version = TagToVersion(release.tag);
        // Mirror metadata is not a trusted ShellExecute target. Build the page address ourselves.
        release.page_url = ParseSemanticVersion(release.version).has_value()
            ? "https://github.com/" + std::string(kReleaseRepository) + "/releases/tag/" +
                EncodeVersionPath(release.tag)
            : std::string(kReleasePageUrl);
        const auto notes = document.find("body");
        if (notes != document.end() && notes->is_string()) release.notes = notes->get<std::string>();
#if ABC_LAUNCHER_RELEASE_SHARE_LINKS
        // Only HTTPS share addresses on the providers' own hosts become ShellExecute targets.
        release.quark_url = FindReleaseShareUrl(
            release.notes, "https://pan.quark.cn/s/", kReleaseQuarkUrl);
        release.baidu_url = FindReleaseShareUrl(
            release.notes, "https://pan.baidu.com/s/", kReleaseBaiduUrl);
#endif
        const auto assets = document.find("assets");
        if (assets != document.end() && assets->is_array()) {
            for (const auto& entry : *assets) {
                if (!entry.is_object()) continue;
                const auto name = entry.find("name");
                const auto url = entry.find("browser_download_url");
                if (name == entry.end() || !name->is_string() ||
                    url == entry.end() || !url->is_string()) {
                    continue;
                }
                ReleaseAsset asset;
                asset.name = name->get<std::string>();
                asset.download_url = url->get<std::string>();
                if (const auto size = entry.find("size");
                    size != entry.end() && size->is_number_unsigned()) {
                    asset.size = size->get<std::uint64_t>();
                }
                // Missing or unsupported digests leave the asset ineligible for automatic install.
                if (const auto digest = entry.find("digest");
                    digest != entry.end() && digest->is_string()) {
                    const std::string value = digest->get<std::string>();
                    constexpr std::string_view prefix{"sha256:"};
                    if (value.starts_with(prefix)) asset.sha256 = value.substr(prefix.size());
                }
                release.assets.push_back(std::move(asset));
            }
        }
        return release;
    } catch (...) {
        // A rate-limit or error answer is an object without a tag; anything unparsable is not a
        // release either, and an update check is not the place to fail loudly.
        return std::nullopt;
    }
}

const ReleaseAsset* FindRuntimeAsset(const ReleaseInfo& release) {
    if (!ParseSemanticVersion(release.version).has_value() ||
        TagToVersion(release.tag) != release.version) return nullptr;
    const std::string name = ABC_BRAND_PASCAL "-" + release.version + std::string(kReleaseRuntimeAssetSuffix);
    const std::string prefix = "https://github.com/" + std::string(kReleaseRepository) +
        "/releases/download/";
    const std::string path = release.tag + '/' + name;
    for (const auto& asset : release.assets) {
        // A github.com host alone also permits executable packages from unrelated repositories.
        if (asset.name == name && asset.size != 0 && IsSha256(asset.sha256) &&
            (asset.download_url == prefix + path ||
             asset.download_url == prefix + EncodeVersionPath(path))) {
            return &asset;
        }
    }
    return nullptr;
}

ReleaseComparison CompareRelease(
    std::string_view local_version, const ReleaseInfo& release) noexcept {
    const auto local = ParseSemanticVersion(local_version);
    const auto remote = ParseSemanticVersion(release.version);
    if (!local.has_value() || !remote.has_value()) return ReleaseComparison::Unknown;
    return CompareSemanticVersionPrecedence(*remote, *local) > 0
        ? ReleaseComparison::Newer : ReleaseComparison::UpToDate;
}

PackageVerification VerifyReleasePackage(
    const std::filesystem::path& archive, const ReleaseAsset& asset) {
    PackageVerification verification;
    if (!IsRegularFile(archive)) {
        verification.check = PackageCheck::Unreadable;
        return verification;
    }
    std::error_code error;
    verification.size = std::filesystem::file_size(archive, error);
    if (error) {
        verification.check = PackageCheck::Unreadable;
        return verification;
    }
    // The length first: it is published for every asset and it already catches a truncated transfer.
    if (asset.size == 0 || verification.size != asset.size) {
        verification.check = PackageCheck::Size;
        return verification;
    }
    verification.sha256 = abc::Sha256FileHex(archive);
    if (verification.sha256.empty()) {
        verification.check = PackageCheck::Unreadable;
        return verification;
    }
    if (!IsSha256(asset.sha256) ||
        !abc::ConstantTimeHexEqual(asset.sha256, verification.sha256)) {
        verification.check = PackageCheck::Digest;
        return verification;
    }
    verification.check = PackageCheck::Ok;
    return verification;
}

PublishResult PublishStagedRelease(
    const std::filesystem::path& staging, const std::filesystem::path& install_root) {
    PublishResult result;
    std::error_code error;
    if (staging.empty() || install_root.empty()) {
        result.failure = "update staging or installation path is unavailable";
        return result;
    }
    // The generated product name is a dynamically initialized inline string.
    // Copy it at use time, after all translation units have been initialized.
    const std::filesystem::path image_name{kLauncherExecutableName};
    const auto staged_image = staging / image_name;
    if (!IsRegularFile(staged_image)) {
        result.failure = "update package does not contain " ABC_BRAND_PASCAL "Launcher.exe";
        return result;
    }
    if (!IsRegularFile(staging / kCorePath)) {
        result.failure = "update package does not contain " ABC_BRAND_PASCAL "\\" ABC_BRAND_PASCAL ".Core.dll";
        return result;
    }
    if (!std::filesystem::is_directory(install_root, error) || error) {
        result.failure = "launcher installation directory is unavailable";
        return result;
    }
    if (IsReparsePoint(staging) || IsReparsePoint(install_root)) {
        result.failure = "update staging or installation directory is a link";
        return result;
    }
    if (!IsRegularFile(install_root / image_name)) {
        result.failure = "installed " ABC_BRAND_PASCAL "Launcher.exe is unavailable";
        return result;
    }

    // A destination inside the source would include the installed tree in
    // its own update, including the user's private settings and logs.
    const auto source_root = std::filesystem::canonical(staging, error);
    if (error) {
        result.failure = "update package directory is unavailable";
        return result;
    }
    const auto destination_root = std::filesystem::canonical(install_root, error);
    if (error || std::mismatch(source_root.begin(), source_root.end(),
            destination_root.begin(), destination_root.end(), SameName).first == source_root.end()) {
        result.failure = "update installation must be outside the package";
        return result;
    }

    // Check the complete destination before replacing any file. A loaded DLL, a locked launcher or
    // a file where the package expects a directory must not leave the core and launcher mismatched.
    struct Entry { std::filesystem::path relative; bool directory; };
    std::vector<Entry> entries;
    for (std::filesystem::recursive_directory_iterator iterator(staging, error), end;
         iterator != end && !error; iterator.increment(error)) {
        const auto& entry = *iterator;
        if (IsReparsePoint(entry.path())) {
            result.failure = "update package contains a link";
            return result;
        }
        const auto relative = entry.path().lexically_relative(staging);
        if (error || relative.empty()) {
            result.failure = "update package path is not confined";
            return result;
        }
        const auto target = install_root / relative;
        const bool directory = entry.is_directory(error);
        if (error || (!directory && !entry.is_regular_file(error))) {
            result.failure = "update package contains an unsupported entry";
            return result;
        }
        if (IsReparsePoint(target)) {
            result.failure = "update destination contains a link: " + PathText(relative);
            return result;
        }
        const bool exists = std::filesystem::exists(target, error);
        if (error || (exists && directory != std::filesystem::is_directory(target, error))) {
            result.failure = "update destination has an incompatible type: " + PathText(relative);
            return result;
        }
        if (directory) {
            entries.push_back({relative, true});
            continue;
        }
        if (exists && PreservesUserFile(relative)) continue;
        // A copy onto itself fails even for two different hard-link names.
        // Detect this during preflight, before copying any earlier payload.
        if (exists && (std::filesystem::equivalent(entry.path(), target, error) || error)) {
            result.failure = "update file and destination must be distinct: " + PathText(relative);
            return result;
        }
        // A staged file can still be locked by its writer. Discover this
        // before any earlier payload is replaced, including the core DLL.
        const HANDLE input = CreateFileW(entry.path().c_str(), GENERIC_READ, FILE_SHARE_READ,
            nullptr, OPEN_EXISTING, FILE_ATTRIBUTE_NORMAL, nullptr);
        if (input == INVALID_HANDLE_VALUE) {
            const DWORD reason = GetLastError();
            result.failure = "update package file is not readable: " + PathText(relative) +
                " (Win32 " + std::to_string(reason) + ')';
            return result;
        }
        CloseHandle(input);
        const bool launcher = SameName(relative, image_name);
        if (exists) {
            const DWORD access = launcher ? DELETE : GENERIC_WRITE;
            const HANDLE file = CreateFileW(target.c_str(), access,
                FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE,
                nullptr, OPEN_EXISTING, FILE_ATTRIBUTE_NORMAL, nullptr);
            if (file == INVALID_HANDLE_VALUE) {
                result.failure = "update destination is not writable: " + PathText(relative) +
                    " (Win32 " + std::to_string(GetLastError()) + ')';
                return result;
            }
            CloseHandle(file);
        }
        if (!launcher) entries.push_back({relative, false});
    }
    if (error) {
        result.failure = "update package could not be read";
        return result;
    }
    // Create missing directories before copying payloads, so a directory creation failure also
    // leaves existing binaries untouched. Preserved files already present were excluded above.
    for (const auto& entry : entries) {
        if (!entry.directory) continue;
        std::filesystem::create_directories(install_root / entry.relative, error);
        if (error) {
            result.failure = "update directory could not be created: " + PathText(entry.relative);
            return result;
        }
    }
    for (const auto& entry : entries) {
        if (entry.directory) continue;
        std::filesystem::copy_file(staging / entry.relative, install_root / entry.relative,
            std::filesystem::copy_options::overwrite_existing, error);
        if (error) {
            result.failure = "update file could not be written: " + PathText(entry.relative);
            return result;
        }
    }

    // The image itself. Windows lets a mapped image be renamed but not overwritten, so the running
    // launcher steps aside and the new one takes its name; the caller starts it, and this process
    // exits holding the renamed image, which the next launch removes.
    const auto installed_image = install_root / image_name;
    const auto replaced_image = install_root / (ReplacedImagePrefix() +
        std::to_wstring(GetCurrentProcessId()) + L"-" + std::to_wstring(GetTickCount64()));
    if (MoveFileExW(installed_image.c_str(), replaced_image.c_str(), MOVEFILE_WRITE_THROUGH) ==
        FALSE) {
        result.failure = "running launcher could not be moved aside (Win32 " +
            std::to_string(GetLastError()) + ')';
        return result;
    }
    if (CopyFileW(staged_image.c_str(), installed_image.c_str(), FALSE) == FALSE) {
        const DWORD copy_error = GetLastError();
        MoveFileExW(replaced_image.c_str(), installed_image.c_str(), MOVEFILE_REPLACE_EXISTING);
        result.failure = "new launcher could not be installed (Win32 " +
            std::to_string(copy_error) + ')';
        return result;
    }
    result.restart_required = true;
    return result;
}

void RemoveUpdateLeftovers(const std::filesystem::path& install_root) noexcept {
    try {
        std::error_code error;
        if (install_root.empty() || !std::filesystem::is_directory(install_root, error) || error) {
            return;
        }
        const std::wstring prefix = ReplacedImagePrefix();
        if (prefix.empty()) return;
        for (std::filesystem::directory_iterator iterator(install_root, error), end;
             iterator != end && !error; iterator.increment(error)) {
            std::error_code entry_error;
            if (!iterator->is_regular_file(entry_error) || entry_error) continue;
            // Only remove the exact <pid>-<tick> names created above. A
            // similarly named user file does not belong to this updater.
            const auto filename = iterator->path().filename().wstring();
            if (!filename.starts_with(prefix)) continue;
            std::wstring_view suffix(filename);
            suffix.remove_prefix(prefix.size());
            const auto dash = suffix.find_first_not_of(L"0123456789");
            if (dash == 0 || dash == suffix.npos || suffix[dash] != L'-' || dash + 1 == suffix.size() ||
                suffix.find_first_not_of(L"0123456789", dash + 1) != suffix.npos) continue;
            std::error_code remove_error;
            std::filesystem::remove(iterator->path(), remove_error);
        }
    } catch (...) {
    }
}

}
ABC_NAMESPACE_END
