#pragma once
#include <abc/hook_manager.hpp>
#include <cstdint>
#include <filesystem>
#include <memory>
#include <string>
#include <string_view>
#include <vector>

ABC_NAMESPACE_BEGIN
namespace unity {


// One addressable function in a build: where it is, and how to tell whether the thing at
// that address is still the function it used to be.
struct UnityResolvedMethod {
    bool resolved{};           // True when `address` is safe to use.
    std::uintptr_t address{};  // Absolute, ready to hand to a hook.
    std::uint64_t rva{};       // What the profile said, for diagnostics.
    std::string how;           // "metadata", "profile", or the reason it failed.
    std::string detail;        // Type/method/signature, for a log line.
};

// Latest resolver result, copied for diagnostics without touching game objects.
struct UnityProfileMethodEvidence {
    std::string key;
    bool bound{};
    bool attempted{};
    std::string how;
    std::uintptr_t address{};
};

/* Loads per-build method addresses and resolves them against the running process.
 *
 * Resolution order per lookup:
 *   1. IL2CPP metadata (`il2cpp_class_from_name` + `il2cpp_class_get_method_from_name`),
 *      which is build-independent.  The method pointer is taken from the live `MethodInfo`,
 *      so no address is assumed.
 *   2. The profile entry, with its `prologue` bytes re-read from the live process and
 *      compared before the address is returned.
 *
 * A miss returns `resolved == false` with the reason in `how`.  It never returns an address
 * it has not verified by one of the two routes above.
 */
class UnityBuildProfile {
public:
    // A borrowed view of one profile entry, so the resolvers can take an entry without
    // depending on how the loader stores it.
    struct EntryView {
        std::string type_name;
        std::string method_name;
        std::string signature;
        std::uint64_t rva{};
        std::vector<unsigned char> prologue;
        int parameter_count{};
        std::string return_type;
        std::vector<std::string> parameter_types;
        bool is_static{};
    };

    // Parses the document and selects a build by verified frame-entry bytes when
    // its module is loaded. No managed calls are made during bootstrap.
    [[nodiscard]] static UnityBuildProfile LoadFromFile(
        const std::filesystem::path& path, std::string* error,
        std::shared_ptr<HookManager> hooks = {}, std::string_view selection_key = {});

    // Select an explicit build id. Without a preference, use the first build with
    // a verified caller-selected entry, or the first listed profile
    // when no build matches (including offline use). Resolution still validates it.
    [[nodiscard]] static UnityBuildProfile Select(
        const std::filesystem::path& path, std::string_view preferred_id, std::string* error,
        std::shared_ptr<HookManager> hooks = {}, std::string_view selection_key = {});

    [[nodiscard]] bool Valid() const noexcept { return valid_; }
    [[nodiscard]] const std::string& BuildId() const noexcept { return build_id_; }
    [[nodiscard]] const std::string& GameAssemblyName() const noexcept {
        return assembly_name_;
    }
    [[nodiscard]] const std::string& Error() const noexcept { return error_; }

    // Resolve a named method key supplied by the caller's profile policy.
    // Offline prepared RVA + executable entry-byte validation only. This can
    // bootstrap the frame clock without invoking managed APIs on Lifecycle.
    [[nodiscard]] UnityResolvedMethod Resolve(std::string_view key) const;
    // Active Game domain only: match the complete metadata method shape first.
    [[nodiscard]] UnityResolvedMethod ResolveInGame(std::string_view key) const;

    // Names of every method this profile knows, for diagnostics.
    [[nodiscard]] std::vector<std::string> MethodKeys() const;

    // Copies share resolution evidence; profile data remains immutable. Reading
    // this snapshot never resolves a method or invokes IL2CPP.
    [[nodiscard]] std::vector<UnityProfileMethodEvidence> MethodEvidence() const;

    // Verified entry bytes for callers which require native calling-convention evidence.
    [[nodiscard]] std::vector<unsigned char> PrologueFor(std::string_view key) const;

private:
    [[nodiscard]] UnityResolvedMethod ResolveMethod(std::string_view key, bool in_game) const;

    struct Entry {
        std::string key;
        std::string type_name;
        std::string method_name;
        std::string signature;
        std::uint64_t rva{};
        std::vector<unsigned char> prologue;
        int parameter_count{};
        std::string return_type;
        std::vector<std::string> parameter_types;
        bool is_static{};
    };

    bool valid_{};
    std::weak_ptr<HookManager> hooks_;
    std::string build_id_;
    std::string assembly_name_{"GameAssembly.dll"};
    std::string error_;
    std::vector<Entry> entries_;
    struct ResolutionEvidence;
    std::shared_ptr<ResolutionEvidence> resolution_evidence_;
};

} // namespace unity
ABC_NAMESPACE_END
