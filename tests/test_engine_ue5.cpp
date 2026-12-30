#include "test_harness.hpp"

#include <abc/hook_manager.hpp>
#include <abc/module_memory_service.hpp>
#include <abc/pattern.hpp>
#include <abc/signature_updater.hpp>
#include <abc/ue5/bit_reader.hpp>
#include <abc/ue5/build_profile.hpp>
#if defined(ABC_UE5_HAS_MODS) && ABC_UE5_HAS_MODS
#include <abc/ue5/pak_mod_catalog.hpp>
#endif
#include <abc/ue5/symbol_resolver.hpp>

#include <Windows.h>

#include <array>
#include <atomic>
#include <cstddef>
#include <cstdint>
#include <cstring>
#include <iomanip>
#include <memory>
#include <sstream>
#include <string>
#include <vector>

namespace {
using namespace abc;
using namespace abc::ue5;
using namespace abc_test;

std::string BytesToHex(const std::uint8_t* data, std::size_t n) {
    std::ostringstream oss;
    for (std::size_t i = 0; i < n; ++i) {
        if (i) oss << ' ';
        oss << std::uppercase << std::hex << std::setw(2) << std::setfill('0')
            << static_cast<unsigned>(data[i]);
    }
    return oss.str();
}

__declspec(noinline) int __fastcall Ue5HookProbeTarget(int a, int b) {
    volatile int acc = a * 17 + b * 23 + 0x2468;
    return acc;
}

__declspec(noinline) int __fastcall Ue5HookProbeDetour(int a, int b) {
    return a + b + 9;
}

struct SynthUe5Memory final : SymbolMemory {
    mem::ModuleInfo mod{};
    std::vector<mem::SectionInfo> secs;
    std::vector<std::uint8_t> buf;
    std::atomic<int> writes{0};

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
    bool Write(std::uintptr_t, const void*, std::size_t) const override {
        const_cast<SynthUe5Memory*>(this)->writes.fetch_add(1);
        return true;
    }
    std::optional<SymbolMemoryRegion> Query(std::uintptr_t address) const override {
        if (address >= mod.base && address < mod.base + buf.size()) {
            return SymbolMemoryRegion{mod.base, buf.size(), MEM_COMMIT, PAGE_EXECUTE_READ, MEM_IMAGE};
        }
        MEMORY_BASIC_INFORMATION mbi{};
        if (VirtualQuery(reinterpret_cast<const void*>(address), &mbi, sizeof(mbi)) == 0) return std::nullopt;
        return SymbolMemoryRegion{
            reinterpret_cast<std::uintptr_t>(mbi.BaseAddress),
            mbi.RegionSize, mbi.State, mbi.Protect, mbi.Type};
    }
};

ABC_TEST(ue5_live_symbol_memory_merges_hooked_originals) {
    auto hooks = std::make_shared<HookManager>(CreateMinHookBackend());
    HookCreateInfo hinfo{};
    REQUIRE(hooks->CreateHook("ue5.test", 1, "probe",
        reinterpret_cast<void*>(&Ue5HookProbeTarget),
        reinterpret_cast<void*>(&Ue5HookProbeDetour), &hinfo));
    REQUIRE(hooks->EnableOwner("ue5.test", 1));

    LiveSymbolMemory live(CreateCoreMemoryServices(), hooks);
    wchar_t exe_buf[MAX_PATH]{};
    REQUIRE(GetModuleFileNameW(nullptr, exe_buf, MAX_PATH) > 0);
    const auto exe_name = fs::path(exe_buf).filename().wstring();
    const auto mod = live.FindModule(exe_name);
    REQUIRE(mod.has_value());

    std::array<std::uint8_t, 12> orig{};
    REQUIRE(hooks->ReadOriginalBytes(
        reinterpret_cast<std::uintptr_t>(&Ue5HookProbeTarget), orig.data(), orig.size()));
    const auto hits = live.Scan(*mod, ".text", BytesToHex(orig.data(), orig.size()), 4);
    REQUIRE(!hits.empty());
    REQUIRE(std::ranges::find(hits, reinterpret_cast<std::uintptr_t>(&Ue5HookProbeTarget)) != hits.end());

    REQUIRE(hooks->RemoveOwner("ue5.test", 1));
}

ABC_TEST(ue5_symbol_resolver_validators_and_recovery) {
    auto smem = std::make_shared<SynthUe5Memory>();
    smem->buf.assign(0x300, 0x90);
    const auto base = reinterpret_cast<std::uintptr_t>(smem->buf.data());
    smem->mod = {L"Game.exe", L"Game.exe", base, smem->buf.size()};
    smem->secs = {{".text", base, smem->buf.size(), IMAGE_SCN_MEM_READ | IMAGE_SCN_MEM_EXECUTE}};

    const std::array<std::uint8_t, 20> fn1{
        0x48, 0x89, 0x5C, 0x24, 0x08, 0x57, 0x48, 0x83, 0xEC, 0x20,
        0x48, 0x8B, 0xD9, 0x48, 0x85, 0xDB, 0x74, 0x02, 0x5F, 0xC3};
    const std::array<std::uint8_t, 42> fn2{
        0x48, 0x89, 0x74, 0x24, 0x10, 0x48, 0x89, 0x7C, 0x24, 0x18,
        0x55, 0x48, 0x83, 0xEC, 0x30, 0x48, 0x8B, 0xF1, 0x48, 0x8B, 0xFA,
        0xE8, 0x11, 0x00, 0x00, 0x00,
        0x48, 0x8B, 0xC6, 0x48, 0x03, 0xC7, 0x48, 0x83, 0xC4, 0x30,
        0x5D, 0xC3, 0xCC, 0xCC, 0xCC, 0xCC};
    std::memcpy(smem->buf.data() + 0x40, fn1.data(), fn1.size());
    std::memcpy(smem->buf.data() + 0x100, fn2.data(), fn2.size());

    BuildProfile prof{};
    ProfileSymbol s1{};
    s1.id = "ue5.Tick";
    s1.module = L"Game.exe";
    s1.section = ".text";
    s1.pattern = BytesToHex(fn1.data(), fn1.size());
    s1.validators = {"tick-anchor-v1", "address-in-section:.text"};
    prof.symbols[s1.id] = s1;

    ProfileSymbol s2{};
    s2.id = "ue5.Recoverable";
    s2.module = L"Game.exe";
    s2.section = ".text";
    s2.pattern = BytesToHex(fn2.data(), fn2.size());
    prof.symbols[s2.id] = s2;

    Sandbox sb("abc-ue5-sym");
    SymbolResolverOptions opts{};
    opts.signature_updater = std::make_shared<SignatureUpdater>(sb.root / "sigs");
    SymbolResolver resolver(smem, SymbolValidatorRegistry{}, opts);

    BuildFingerprint fp{};
    fp.id = "synth-ue5";
    fp.module = L"Game.exe";

    const auto snap1 = resolver.Resolve(fp, &prof);
    REQUIRE(snap1.FindSymbol("ue5.Tick") != nullptr && snap1.FindSymbol("ue5.Tick")->Available());
    REQUIRE(snap1.FindSymbol("ue5.Recoverable") != nullptr && snap1.FindSymbol("ue5.Recoverable")->Available());

    smem->buf[0x100 + 22] = 0x22;
    const auto snap2 = resolver.Resolve(fp, &prof);
    REQUIRE(snap2.FindSymbol("ue5.Recoverable") != nullptr && snap2.FindSymbol("ue5.Recoverable")->Available());
    REQUIRE(snap2.FindSymbol("ue5.Recoverable")->address == base + 0x100);
}

ABC_TEST(ue5_streaming_source_layout_validator) {
    auto smem = std::make_shared<SynthUe5Memory>();
    smem->buf.assign(0x200, 0);
    const auto base = reinterpret_cast<std::uintptr_t>(smem->buf.data());
    smem->mod = {L"Game.exe", L"Game.exe", base, smem->buf.size()};
    smem->secs = {{".text", base, smem->buf.size(), IMAGE_SCN_MEM_READ | IMAGE_SCN_MEM_EXECUTE}};

    struct FakeVTable { std::uintptr_t slots[4]{0x1000, 0x2000, 0x3000, 0x4000}; } vt{};
    struct FakeScene { double loc[3]{10.0, 20.0, 30.0}; } scene{};
    struct FakePawn { void* root_comp{}; } pawn{&scene};
    struct FakeController { void* vptr{}; void* pawn_ptr{}; } ctrl{&vt, &pawn};
    struct FakeLocalPlayer { std::uintptr_t pad{}; void* controller{}; } lp{0, &ctrl};
    void* lp_arr[1] = {&lp};
    struct FakeGameInstance { void** lp_data{}; std::int32_t lp_num{1}; std::int32_t lp_max{1}; } gi{lp_arr, 1, 1};
    struct FakeWorld { void* owning_gi{}; } world{&gi};
    void* gworld_ptr = &world;

    BuildProfile prof{};
    prof.layout["world.gameInstance"] = static_cast<std::int64_t>(offsetof(FakeWorld, owning_gi));
    prof.layout["gameInstance.localPlayers"] = static_cast<std::int64_t>(offsetof(FakeGameInstance, lp_data));
    prof.layout["localPlayer.controller"] = static_cast<std::int64_t>(offsetof(FakeLocalPlayer, controller));
    prof.layout["controller.pawn"] = static_cast<std::int64_t>(offsetof(FakeController, pawn_ptr));
    prof.layout["actor.rootComponent"] = static_cast<std::int64_t>(offsetof(FakePawn, root_comp));
    prof.layout["sceneComponent.location"] = static_cast<std::int64_t>(offsetof(FakeScene, loc));
    prof.layout["controller.streamingSourceVtableOffset"] = 16;

    ProfileResolutionSnapshot snap{};
    snap.symbols["ue5.GWorld"] = {
        "ue5.GWorld", SymbolResolutionState::Resolved, L"Game.exe",
        reinterpret_cast<std::uintptr_t>(&gworld_ptr),
        reinterpret_cast<std::uintptr_t>(&gworld_ptr), 0};

    FeatureLayoutValidatorRegistry fvals;
    const auto res = fvals.Validate("ue5-streaming-source-layout-v1", prof, "ue5.streaming-source", snap, *smem);
    CHECK_MSG(res.valid, res.message);
}

ABC_TEST(ue5_bit_reader_and_pak_catalog) {
    const std::array<std::uint8_t, 4> raw{0b10110101u, 0x05u, 0x00u, 0x00u};
    Ue5BitReader reader(raw, raw.size() * 8);
    bool b0 = false, b1 = false, b2 = false;
    REQUIRE(reader.ReadBit(b0) && b0 == true);
    REQUIRE(reader.ReadBit(b1) && b1 == false);
    REQUIRE(reader.ReadBit(b2) && b2 == true);
    std::uint32_t packed = 0;
    REQUIRE(reader.ReadSerializeInt(16, packed));
    REQUIRE(packed < 16);

#if defined(ABC_UE5_HAS_MODS) && ABC_UE5_HAS_MODS
    Sandbox sb("abc-ue5-pakcat");
    WriteFile(sb.root / "SampleMod" / "SampleMod_P.pak", "not-a-real-pak-placeholder");
    const auto mods = ReadPakModCatalog(sb.root, nlohmann::json::object());
    REQUIRE(mods.size() == 1);
    REQUIRE(mods[0].name == "SampleMod");
#endif
}

}  // namespace

ABC_TEST_MAIN()
