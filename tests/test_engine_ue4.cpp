#include "test_harness.hpp"

#include <abc/hook_manager.hpp>
#include <abc/module_memory_service.hpp>
#include <abc/pattern.hpp>
#include <abc/plugin_capability_policy.hpp>
#include <abc/ue4/build_profile.hpp>
#include <abc/ue4/cooked_properties.hpp>
#include <abc/ue4/plugin_capabilities.hpp>
#include <abc/ue4/plugin_service_extension.hpp>
#include <abc/ue4/process_event.hpp>
#include <abc/ue4/streaming_source_override.hpp>
#include <abc/ue4/symbol_resolver.hpp>
#include <abc/ue4/traits.hpp>

#include <Windows.h>

#include <array>
#include <cmath>
#include <cstddef>
#include <cstdint>
#include <cstring>
#include <limits>
#include <memory>
#include <string>
#include <vector>

namespace {
using namespace abc;
using namespace abc::ue4;
using namespace abc_test;

struct SynthUe4Memory final : SymbolMemory {
    mem::ModuleInfo mod{};
    std::vector<mem::SectionInfo> secs;
    std::vector<std::uint8_t> buf;

    std::optional<mem::ModuleInfo> FindModule(std::wstring_view name) const override {
        return name == mod.name ? std::optional<mem::ModuleInfo>(mod) : std::nullopt;
    }
    std::vector<mem::SectionInfo> Sections(const mem::ModuleInfo& m) const override {
        return m.base == mod.base ? secs : std::vector<mem::SectionInfo>{};
    }
    std::vector<std::uintptr_t> Scan(const mem::ModuleInfo& m, std::string_view sec,
                                     std::string_view pat, std::size_t limit) const override {
        if (m.base != mod.base || sec != ".text") return {};
        const auto parsed = mem::Pattern::Parse(pat);
        std::vector<std::uintptr_t> out;
        for (auto off : parsed.FindAll(buf, limit)) out.push_back(mod.base + off);
        return out;
    }
    bool Read(std::uintptr_t address, void* dst, std::size_t size) const override {
        if (address >= mod.base && address + size <= mod.base + buf.size()) {
            std::memcpy(dst, buf.data() + (address - mod.base), size);
            return true;
        }
        return mem::ReadMemoryInto(address, dst, size);
    }
    bool Write(std::uintptr_t, const void*, std::size_t) const override { return true; }
    std::optional<SymbolMemoryRegion> Query(std::uintptr_t address) const override {
        if (address >= mod.base && address < mod.base + buf.size()) {
            return SymbolMemoryRegion{mod.base, buf.size(), MEM_COMMIT, PAGE_EXECUTE_READ, MEM_IMAGE};
        }
        MEMORY_BASIC_INFORMATION mbi{};
        if (VirtualQuery(reinterpret_cast<const void*>(address), &mbi, sizeof(mbi)) == 0) {
            return std::nullopt;
        }
        return SymbolMemoryRegion{
            reinterpret_cast<std::uintptr_t>(mbi.BaseAddress),
            mbi.RegionSize, mbi.State, mbi.Protect, mbi.Type};
    }
};

__declspec(noinline) void __fastcall Ue4StreamingSourceTarget(
    void* controller, float* location, float* rotation) {
    volatile std::uintptr_t tag = reinterpret_cast<std::uintptr_t>(controller);
    if (location != nullptr) {
        location[0] = 1.0f + static_cast<float>(tag & 1U);
        location[1] = 2.0f;
        location[2] = 3.0f;
    }
    if (rotation != nullptr) {
        rotation[0] = 4.0f;
        rotation[1] = 5.0f;
        rotation[2] = 6.0f;
    }
}

ABC_TEST(ue4_traits_and_capabilities) {
    REQUIRE(kTraits.generation == UeGeneration::Ue4);
    REQUIRE(kTraits.vector_precision == UeVectorPrecision::Float32);
    REQUIRE(kTraits.gworld_symbol == "ue4.GWorld");
    REQUIRE(kTraits.fnamepool_symbol == "ue4.FNamePool");
    REQUIRE(kTraits.streaming_source_layout_validator == "ue4-streaming-source-layout-v1");

    PluginCapabilityPolicyBuilder builder;
    RegisterUe4PluginCapabilities(builder);
    const auto policy = builder.Build();
    REQUIRE(policy != nullptr);
    REQUIRE(policy->IsKnownCapability("ue4-world"));
    REQUIRE(policy->IsKnownCapability("ue4-ahud"));
    REQUIRE(policy->IsKnownCapability("ue4-streaming-source"));
    REQUIRE(!policy->IsKnownCapability("ue5-world"));
    REQUIRE(policy->RequiredCapability(ABC_BRAND_SERVICE_PFX "ue4.world") == "ue4-world");
    REQUIRE(policy->RequiredCapability(ABC_BRAND_SERVICE_PFX "ue4.process-event") == "game-events");

    Ue4PluginServiceExtension extension;
    PluginCapabilityPolicyBuilder ext_builder;
    extension.RegisterCapabilities(ext_builder);
    REQUIRE(ext_builder.Build()->IsKnownCapability("ue4-objects"));
}

ABC_TEST(ue4_names_and_streaming_source_float32_validator) {
    auto smem = std::make_shared<SynthUe4Memory>();
    smem->buf.assign(0x200, 0);
    const auto base = reinterpret_cast<std::uintptr_t>(smem->buf.data());
    smem->mod = {L"UE4Game.exe", L"UE4Game.exe", base, smem->buf.size()};
    smem->secs = {{".text", base, smem->buf.size(), IMAGE_SCN_MEM_READ | IMAGE_SCN_MEM_EXECUTE}};

    // Synthetic FNamePool block 0 with narrow "None" sentinel (length=4 << 6).
    alignas(8) std::array<std::uint8_t, 16> name_block{};
    const std::uint16_t none_header = static_cast<std::uint16_t>(4U << 6U);
    std::memcpy(name_block.data(), &none_header, sizeof(none_header));
    std::memcpy(name_block.data() + 2, "None", 4);
    struct FakeNamePool { std::uint8_t pad[16]{}; void* blocks[2]{}; } name_pool{};
    name_pool.blocks[0] = name_block.data();

    // Synthetic LocalPlayer chain with 32-bit float[3] location followed by NaN
    // trailing bytes so a 64-bit double[3] reader would fail.
    struct FakeVTable { std::uintptr_t slots[4]{0x1000, 0x2000, 0x3000, 0x4000}; } vt{};
    struct FakeScene {
        float loc[3]{12.5f, -45.25f, 99.0f};
        float poison[3]{
            std::numeric_limits<float>::quiet_NaN(),
            std::numeric_limits<float>::quiet_NaN(),
            std::numeric_limits<float>::quiet_NaN()};
    } scene{};
    struct FakePawn { void* root_comp{}; } pawn{&scene};
    struct FakeController { void* vptr{}; void* pawn_ptr{}; } ctrl{&vt, &pawn};
    struct FakeLocalPlayer { std::uintptr_t pad{}; void* controller{}; } lp{0, &ctrl};
    void* lp_arr[1] = {&lp};
    struct FakeGameInstance { void** lp_data{}; std::int32_t lp_num{1}; std::int32_t lp_max{1}; } gi{lp_arr, 1, 1};
    struct FakeWorld { void* owning_gi{}; } world{&gi};
    void* gworld_ptr = &world;

    BuildProfile prof{};
    prof.layout["names.blocksOffset"] = static_cast<std::int64_t>(offsetof(FakeNamePool, blocks));
    prof.layout["names.blockBits"] = 16;
    prof.layout["names.entryStride"] = 2;
    prof.layout["names.headerLengthShift"] = 6;
    prof.layout["world.gameInstance"] = static_cast<std::int64_t>(offsetof(FakeWorld, owning_gi));
    prof.layout["gameInstance.localPlayers"] = static_cast<std::int64_t>(offsetof(FakeGameInstance, lp_data));
    prof.layout["localPlayer.controller"] = static_cast<std::int64_t>(offsetof(FakeLocalPlayer, controller));
    prof.layout["controller.pawn"] = static_cast<std::int64_t>(offsetof(FakeController, pawn_ptr));
    prof.layout["actor.rootComponent"] = static_cast<std::int64_t>(offsetof(FakePawn, root_comp));
    prof.layout["sceneComponent.location"] = static_cast<std::int64_t>(offsetof(FakeScene, loc));
    prof.layout["controller.streamingSourceVtableOffset"] = 16;

    ProfileResolutionSnapshot snap{};
    snap.symbols["ue4.FNamePool"] = {
        "ue4.FNamePool", SymbolResolutionState::Resolved, L"UE4Game.exe",
        reinterpret_cast<std::uintptr_t>(&name_pool),
        reinterpret_cast<std::uintptr_t>(&name_pool), 0};
    snap.symbols["ue4.GWorld"] = {
        "ue4.GWorld", SymbolResolutionState::Resolved, L"UE4Game.exe",
        reinterpret_cast<std::uintptr_t>(&gworld_ptr),
        reinterpret_cast<std::uintptr_t>(&gworld_ptr), 0};

    FeatureLayoutValidatorRegistry fvals;
    const auto names_res = fvals.Validate("ue4-names-layout-v1", prof, "ue4.names", snap, *smem);
    CHECK_MSG(names_res.valid, names_res.message);

    const auto stream_res = fvals.Validate(
        "ue4-streaming-source-layout-v1", prof, "ue4.streaming-source", snap, *smem);
    CHECK_MSG(stream_res.valid, stream_res.message);
}

ABC_TEST(ue4_cooked_default_float32_raw_structs) {
    // 5 unversioned properties: Vector(12), Rotator(12), Quat(16), Vector2D(8), Transform(40).
    // Header word: skip=0, masked=0, is_last=1 (256), count=5 (5 << 9 = 2560) => 2816 (0x0B00).
    const std::vector<Ue4CookedProperty> props{
        {"Location", 0, {"StructProperty", "Vector", 0, {}}},
        {"Rotation", 0, {"StructProperty", "Rotator", 0, {}}},
        {"Orientation", 0, {"StructProperty", "Quat", 0, {}}},
        {"Offset2D", 0, {"StructProperty", "Vector2D", 0, {}}},
        {"WorldTransform", 0, {"StructProperty", "Transform", 0, {}}},
    };
    const Ue4CookedSchemas schemas{};

    auto make_stream = [](std::size_t payload_bytes) {
        std::vector<std::uint8_t> out;
        const std::uint16_t hdr = static_cast<std::uint16_t>((5U << 9U) | 256U);
        out.push_back(static_cast<std::uint8_t>(hdr & 0xFFU));
        out.push_back(static_cast<std::uint8_t>(hdr >> 8U));
        out.resize(out.size() + payload_bytes, 0);
        // Trailing null sparse-class-data uint32.
        out.resize(out.size() + 4, 0);
        return out;
    };

    // UE4 payload = 12 + 12 + 16 + 8 + 40 = 88 bytes.
    const auto ue4_bytes = make_stream(88);
    REQUIRE(ValidateUe4CookedDefault(ue4_bytes, props, schemas, 0, 0, 0));
    REQUIRE(!ue::ValidateUeCookedDefault(
        ue4_bytes, props, schemas, 0, 0, 0, UeVectorPrecision::Float64));

    // UE5 LWC payload = 24 + 24 + 32 + 16 + 80 = 176 bytes must be rejected by UE4 validator.
    const auto ue5_bytes = make_stream(176);
    REQUIRE(!ValidateUe4CookedDefault(ue5_bytes, props, schemas, 0, 0, 0));
    REQUIRE(ue::ValidateUeCookedDefault(
        ue5_bytes, props, schemas, 0, 0, 0, UeVectorPrecision::Float64));
}

ABC_TEST(ue4_streaming_source_override_float32_hook) {
    auto hooks = std::make_shared<HookManager>(CreateMinHookBackend());
    Ue4StreamingSourceOverride override_hook(hooks);
    int fake_controller = 42;
    int other_controller = 7;

    REQUIRE(override_hook.Install(
        reinterpret_cast<std::uintptr_t>(&fake_controller),
        reinterpret_cast<std::uintptr_t>(&Ue4StreamingSourceTarget)));
    override_hook.SetOverride(
        {100.5, -200.25, 300.0}, {10.0, 20.0, 30.0}, true, std::chrono::milliseconds::zero());

    float loc[3]{};
    float rot[3]{};
    Ue4StreamingSourceTarget(&fake_controller, loc, rot);
    REQUIRE(std::fabs(loc[0] - 100.5f) < 1e-4f);
    REQUIRE(std::fabs(loc[1] - (-200.25f)) < 1e-4f);
    REQUIRE(std::fabs(loc[2] - 300.0f) < 1e-4f);
    REQUIRE(std::fabs(rot[0] - 10.0f) < 1e-4f);
    REQUIRE(std::fabs(rot[1] - 20.0f) < 1e-4f);
    REQUIRE(std::fabs(rot[2] - 30.0f) < 1e-4f);

    // Other controller instances must pass through untouched.
    Ue4StreamingSourceTarget(&other_controller, loc, rot);
    REQUIRE(std::fabs(loc[1] - 2.0f) < 1e-4f);
    REQUIRE(std::fabs(rot[0] - 4.0f) < 1e-4f);

    override_hook.Remove();
    REQUIRE(!override_hook.Installed());
}

ABC_TEST(ue4_build_profile_reflection_contract_validation) {
    const std::string valid_profile_json = R"({
      "schemaVersion": 1,
      "game": "ue4test",
      "symbols": {
        "ue4.GWorld": { "module": "UE4Game.exe", "section": ".text", "pattern": "48 8B 1D ?? ?? ?? ??", "resolve": { "kind": "rip-rel32", "offset": 3, "instructionSize": 7 }, "validators": ["world-shape-v1"], "requiredBy": ["ue4.world", "ue4.actors"] },
        "ue4.FNamePool": { "module": "UE4Game.exe", "section": ".text", "pattern": "48 8D 05 ?? ?? ?? ??", "resolve": { "kind": "rip-rel32", "offset": 3, "instructionSize": 7 }, "validators": ["name-pool-v1"], "requiredBy": ["ue4.names", "ue4.actors"] },
        "ue4.GameTick": { "module": "UE4Game.exe", "section": ".text", "pattern": "48 8B C4 55", "resolve": { "kind": "direct" }, "validators": ["executable"], "requiredBy": ["ue4.world", "ue4.actors"] }
      },
      "features": {
        "ue4.world": ["ue4.GWorld", "ue4.GameTick"],
        "ue4.names": ["ue4.FNamePool"],
        "ue4.actors": ["ue4.GWorld", "ue4.GameTick", "ue4.FNamePool"]
      },
      "featureDependencies": {
        "ue4.actors": ["ue4.world", "ue4.names"]
      },
      "featureLayoutValidators": {
        "ue4.names": ["ue4-names-layout-v1"],
        "ue4.actors": ["ue4-actors-reflection-v1"]
      },
      "layout": {
        "world.persistentLevel": 48,
        "level.actors": 152,
        "object.class": 16,
        "object.nameOffset": 24,
        "object.outer": 32,
        "names.blocksOffset": 16,
        "names.blockBits": 16,
        "names.entryStride": 2,
        "names.headerLengthShift": 6
      }
    })";
    const auto ok = ParseBuildProfile(valid_profile_json, "synthetic-ue4.json");
    CHECK_MSG(ok.Ok(), ok.diagnostics.empty() ? "" : ok.diagnostics.front().message);

    // Omitting ue4-actors-reflection-v1 must fail UE4 contract validation.
    std::string broken_json = valid_profile_json;
    const auto pos = broken_json.find("ue4-actors-reflection-v1");
    REQUIRE(pos != std::string::npos);
    broken_json.replace(pos, std::strlen("ue4-actors-reflection-v1"), "wrong-validator");
    const auto bad = ParseBuildProfile(broken_json, "synthetic-ue4-broken.json");
    REQUIRE(!bad.Ok());
}

}  // namespace

ABC_TEST_MAIN()
