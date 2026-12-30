#include <abc/cli/plugin_cli.hpp>

#include <abc/artifact_bundle.hpp>
#include <abc/artifact_crypto.hpp>
#include <abc/path_utf8.hpp>
#include <abc/plugin_capability_policy.hpp>
#include <abc/plugin_manifest.hpp>
#include <abc/plugin_package.hpp>

#include <Windows.h>

#include <algorithm>
#include <array>
#include <cctype>
#include <cstddef>
#include <filesystem>
#include <fstream>
#include <functional>
#include <iostream>
#include <stdexcept>
#include <string>
#include <string_view>
#include <system_error>
#include <vector>

ABC_NAMESPACE_BEGIN
namespace cli {
namespace {

namespace fs = std::filesystem;

struct Handle final {
    HANDLE value{INVALID_HANDLE_VALUE};
    ~Handle() {
        if (value != INVALID_HANDLE_VALUE) CloseHandle(value);
    }
    Handle() = default;
    Handle(const Handle&) = delete;
    Handle& operator=(const Handle&) = delete;
};

std::string LowerAscii(std::string_view input) {
    std::string out(input);
    for (char& ch : out) ch = static_cast<char>(std::tolower(static_cast<unsigned char>(ch)));
    return out;
}

std::string Utf8Path(const fs::path& path) {
    return GenericPathToUtf8(path);
}

[[noreturn]] void Fail(const std::string& message) {
    throw std::runtime_error(message);
}

bool SameName(const fs::path& value, const wchar_t* expected) {
    return CompareStringOrdinal(value.c_str(), -1, expected, -1, TRUE) == CSTR_EQUAL;
}

// Reject reparse components, then resolve the existing prefix by handle so DOS,
// extended-length and short-name aliases compare as the same physical directory.
fs::path CheckedPath(const fs::path& input) {
    if (input.empty()) Fail("path is empty");
    const auto absolute = fs::absolute(input).lexically_normal();
    auto current = absolute.root_path();
    auto existing = current;
    fs::path tail;
    bool missing{};
    for (const auto& part : absolute.relative_path()) {
        if (part.empty()) continue;
        if (missing) {
            tail /= part;
            continue;
        }
        current /= part;
        const auto attributes = GetFileAttributesW(current.c_str());
        if (attributes == INVALID_FILE_ATTRIBUTES) {
            const auto error = GetLastError();
            if (error == ERROR_FILE_NOT_FOUND || error == ERROR_PATH_NOT_FOUND) {
                missing = true;
                tail /= part;
                continue;
            }
            Fail("path attributes unavailable: " + Utf8Path(current));
        }
        if ((attributes & FILE_ATTRIBUTE_REPARSE_POINT) != 0) {
            Fail("reparse points are not package paths: " + Utf8Path(current));
        }
        existing = current;
    }
    Handle handle;
    handle.value = CreateFileW(
        existing.c_str(), FILE_READ_ATTRIBUTES,
        FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE, nullptr, OPEN_EXISTING,
        FILE_FLAG_BACKUP_SEMANTICS | FILE_FLAG_OPEN_REPARSE_POINT, nullptr);
    if (handle.value == INVALID_HANDLE_VALUE) {
        Fail("cannot open path identity: " + Utf8Path(existing));
    }
    const DWORD required = GetFinalPathNameByHandleW(handle.value, nullptr, 0, FILE_NAME_NORMALIZED);
    if (required == 0) Fail("path identity is unavailable: " + Utf8Path(existing));
    std::wstring name(required, L'\0');
    const DWORD written = GetFinalPathNameByHandleW(
        handle.value, name.data(), required, FILE_NAME_NORMALIZED);
    if (written == 0 || written >= required) Fail("path identity changed while resolving");
    name.resize(written);
    return tail.empty() ? fs::path(name) : fs::path(name) / tail;
}

bool Within(const fs::path& root, const fs::path& candidate) {
    auto prefix = root.native();
    const auto value = candidate.native();
    while (prefix.size() > root.root_path().native().size() &&
           (prefix.back() == L'\\' || prefix.back() == L'/')) {
        prefix.pop_back();
    }
    if (value.size() < prefix.size() ||
        CompareStringOrdinal(
            prefix.c_str(), static_cast<int>(prefix.size()),
            value.c_str(), static_cast<int>(prefix.size()), TRUE) != CSTR_EQUAL) {
        return false;
    }
    return value.size() == prefix.size() || prefix.back() == L'\\' || prefix.back() == L'/' ||
        value[prefix.size()] == L'\\' || value[prefix.size()] == L'/';
}

std::vector<fs::path> PackageFiles(const fs::path& root) {
    std::vector<fs::path> files;
    std::uint64_t total{};
    for (fs::recursive_directory_iterator it(root), end; it != end; ++it) {
        const auto relative = it->path().lexically_relative(root);
        CheckedPath(it->path());
        if (!relative.empty() && SameName(*relative.begin(), L".cache")) {
            if (it->is_directory()) it.disable_recursion_pending();
            continue;
        }
        if (it->is_directory()) continue;
        if (!it->is_regular_file()) Fail("package contains a non-file entry");
        const auto confined = OpenConfinedPluginPackageFile(root, Utf8Path(relative));
        if (!confined.Ok()) Fail("package entry: " + confined.message);
        const auto size = it->file_size();
        if (size > kMaximumArtifactBundleBytes || total > kMaximumArtifactBundleBytes - size ||
            files.size() >= kMaximumArtifactBundleEntries) {
            Fail("package exceeds artifact size or entry limits");
        }
        total += size;
        files.push_back(relative);
    }
    std::sort(files.begin(), files.end());
    return files;
}

std::string ReadManifest(const fs::path& root) {
    Handle handle;
    const auto opened = OpenConfinedPluginPackageFile(root, "manifest.json", false, &handle.value);
    if (!opened.Ok()) Fail("manifest.json: " + opened.message);
    LARGE_INTEGER size{};
    if (!GetFileSizeEx(handle.value, &size) || size.QuadPart < 0 ||
        static_cast<std::uint64_t>(size.QuadPart) > kMaximumPluginManifestBytes) {
        Fail("manifest.json is unreadable or too large");
    }
    std::string document(static_cast<std::size_t>(size.QuadPart), '\0');
    DWORD read{};
    if (!ReadFile(handle.value, document.data(), static_cast<DWORD>(document.size()), &read, nullptr) ||
        read != document.size()) {
        Fail("manifest.json read failed");
    }
    return document;
}

struct ValidatedPackage final {
    PluginManifest manifest;
    fs::path root;
    std::vector<fs::path> files;
};

ValidatedPackage Validate(const fs::path& input, bool print_success, const PluginCliSpec& spec) {
    const auto root = CheckedPath(input);
    if (!fs::is_directory(root)) Fail("package directory is unavailable: " + Utf8Path(root));
    auto parsed = ParsePluginManifest(ReadManifest(root));
    for (const auto& diagnostic : parsed.diagnostics) {
        std::cerr << "manifest[" << static_cast<unsigned>(diagnostic.code) << "] "
                  << diagnostic.path << ": " << diagnostic.message << '\n';
    }
    if (!parsed.Ok()) Fail("manifest validation failed");
    if (spec.validate_manifest && !spec.validate_manifest(*parsed.manifest)) {
        Fail("manifest policy validation failed");
    }
    const auto entry = OpenConfinedPluginPackageFile(root, parsed.manifest->entry, true);
    if (!entry.Ok()) Fail("entry: " + entry.message);
    auto files = PackageFiles(root);
    if (print_success) {
        std::cout << "valid id=" << parsed.manifest->id << " version="
                  << parsed.manifest->version.ToString() << " entry="
                  << Utf8Path(entry.path.filename()) << '\n';
    }
    return {std::move(*parsed.manifest), root, std::move(files)};
}

class StagingDirectory final {
public:
    explicit StagingDirectory(fs::path path) : path_(CheckedPath(path)) {
        if (!fs::create_directory(path_)) Fail("staging directory already exists");
    }
    ~StagingDirectory() {
        if (!active_) return;
        try {
            CheckedPath(path_);
            std::vector<fs::path> entries;
            for (fs::recursive_directory_iterator it(path_), end; it != end; ++it) {
                const auto entry = CheckedPath(it->path());
                if (!Within(path_, entry) || entry == path_) return;
                entries.push_back(entry);
            }
            std::sort(entries.begin(), entries.end(), std::greater<fs::path>());
            for (const auto& entry : entries) {
                CheckedPath(entry);
                fs::remove(entry);
            }
            fs::remove(path_);
        } catch (...) {
        }
    }
    const fs::path& Path() const noexcept { return path_; }
    void Release() noexcept { active_ = false; }

private:
    fs::path path_;
    bool active_{true};
};

void CopyEntry(const ValidatedPackage& package, const fs::path& relative, const fs::path& destination) {
    Handle source;
    const auto opened = OpenConfinedPluginPackageFile(
        package.root, Utf8Path(relative), false, &source.value);
    if (!opened.Ok()) Fail("source entry: " + opened.message);
    const auto target = CheckedPath(destination / relative);
    if (!Within(destination, target)) Fail("copy target escaped staging");
    fs::create_directories(target.parent_path());
    CheckedPath(target.parent_path());
    Handle output;
    output.value = CreateFileW(
        target.c_str(), GENERIC_WRITE, 0, nullptr, CREATE_NEW,
        FILE_ATTRIBUTE_NORMAL | FILE_FLAG_OPEN_REPARSE_POINT, nullptr);
    if (output.value == INVALID_HANDLE_VALUE) Fail("cannot create package entry: " + Utf8Path(relative));
    std::array<std::byte, 64 * 1024> buffer{};
    for (;;) {
        DWORD read{};
        if (!ReadFile(source.value, buffer.data(), static_cast<DWORD>(buffer.size()), &read, nullptr)) {
            Fail("package entry read failed");
        }
        if (read == 0) break;
        DWORD written{};
        if (!WriteFile(output.value, buffer.data(), read, &written, nullptr) || written != read) {
            Fail("package entry write failed");
        }
    }
}

void Pack(const fs::path& input, const fs::path& output_root, const PluginCliSpec& spec) {
    const auto package = Validate(input, false, spec);
    const auto output = CheckedPath(output_root);
    if (Within(package.root, output) || Within(output, package.root)) {
        Fail("input and output directory trees must not overlap");
    }
    const auto destination = CheckedPath(output / package.manifest.id);
    if (!spec.replace_existing_output && fs::exists(destination)) {
        Fail("output package already exists; choose a fresh output directory");
    }
    fs::create_directories(output);
    CheckedPath(output);

    StagingDirectory scratch(output / (package.manifest.id + ".staging-" +
        std::to_string(GetCurrentProcessId()) + "-" + std::to_string(GetTickCount64())));
    const fs::path staging = spec.replace_existing_output ? (scratch.Path() / L"next") : scratch.Path();
    if (spec.replace_existing_output) {
        fs::create_directory(staging);
    }

    std::vector<fs::path> copied;
    for (const auto& relative : package.files) {
        if (SameName(relative, L"package.sha256")) continue;
        CopyEntry(package, relative, staging);
        copied.push_back(relative);
    }
    const auto staged = Validate(staging, false, spec);
    if (staged.manifest.id != package.manifest.id) Fail("manifest changed while packing");

    std::ofstream hashes(staging / L"package.sha256", std::ios::binary | std::ios::trunc);
    for (const auto& relative : copied) {
        const auto digest = Sha256FileHex(staging / relative, kMaximumArtifactBundleBytes);
        if (digest.empty()) Fail("package hash failed: " + Utf8Path(relative));
        hashes << digest << "  " << Utf8Path(relative) << '\n';
    }
    hashes.close();
    if (!hashes) Fail("package hash manifest write failed");

    CheckedPath(destination);
    if (!spec.replace_existing_output) {
        if (fs::exists(destination)) Fail("output package appeared before publication");
        fs::rename(staging, destination);
        scratch.Release();
    } else {
        const fs::path previous = scratch.Path() / L"previous";
        std::error_code error;
        for (int attempt = 0; attempt < 20; ++attempt) {
            error.clear();
            const bool replace = fs::exists(destination, error);
            if (!error && replace) {
                if (!fs::is_directory(destination, error)) {
                    Fail("commit failed: destination is not a package directory");
                }
                fs::rename(destination, previous, error);
            }
            if (!error) {
                fs::rename(staging, destination, error);
                if (!error) break;
                if (replace) {
                    std::error_code restore;
                    fs::rename(previous, destination, restore);
                    if (restore) {
                        scratch.Release();
                        Fail("commit failed: previous package retained at " + Utf8Path(previous));
                    }
                }
            }
            if (error.value() != ERROR_ACCESS_DENIED && error.value() != ERROR_SHARING_VIOLATION &&
                error.value() != ERROR_LOCK_VIOLATION) {
                break;
            }
            Sleep(25);
        }
        if (error) Fail("commit failed: " + error.message());
    }
    std::cout << "packed id=" << package.manifest.id << " output=" << Utf8Path(destination)
              << " files=" << copied.size() + 1 << '\n';
}

void Bundle(const fs::path& input, const fs::path& output_file, const PluginCliSpec& spec) {
    const auto package = Validate(input, false, spec);
    const auto output = CheckedPath(output_file);
    if (Within(package.root, output)) Fail("bundle output must be outside the input package");
    if (fs::exists(output) && !fs::is_regular_file(output)) Fail("bundle output is not a regular file");
    const auto leaf = ValidatePluginPackageRelativePath(Utf8Path(output.filename()));
    if (!leaf.Ok()) Fail("bundle output filename: " + leaf.message);
    const auto temporary = CheckedPath(output.wstring() + L".tmp-" + std::to_wstring(GetCurrentProcessId()));
    if (fs::exists(temporary)) Fail("bundle temporary path already exists");
    const auto result = CreateArtifactBundle(package.root, output);
    if (!result.Ok()) Fail("bundle failed: " + result.message);
    std::cout << "bundled output=" << Utf8Path(output) << " files=" << result.entries
              << " bytes=" << result.bytes << '\n';
}

}  // namespace

int RunPluginCli(int argc, wchar_t** argv, const PluginCliSpec& spec) {
    const std::string lower_brand = LowerAscii(ABC_BRAND_PASCAL);
    const std::string tool = spec.tool_name.empty() ? (lower_brand + "-plugin") : spec.tool_name;
    const std::string ext = spec.bundle_extension.empty()
        ? ("." + lower_brand + "-package") : spec.bundle_extension;

    const auto usage = [&]() {
        std::cerr << "usage:\n"
                  << "  " << tool << " validate <package-dir>\n"
                  << "  " << tool << " pack <package-dir> --output <directory>\n"
                  << "  " << tool << " bundle <packed-package-dir> --output <file" << ext << ">\n";
    };

    try {
        if (argc == 3 && std::wstring_view(argv[1]) == L"validate") {
            static_cast<void>(Validate(argv[2], true, spec));
            return 0;
        }
        if (argc == 5 && std::wstring_view(argv[3]) == L"--output") {
            const std::wstring_view command(argv[1]);
            if (command == L"pack") {
                Pack(argv[2], argv[4], spec);
                return 0;
            }
            if (command == L"bundle") {
                Bundle(argv[2], argv[4], spec);
                return 0;
            }
        }
        usage();
        return 1;
    } catch (const std::exception& error) {
        std::cerr << tool << ": " << error.what() << '\n';
        return 2;
    }
}

}  // namespace cli
ABC_NAMESPACE_END
