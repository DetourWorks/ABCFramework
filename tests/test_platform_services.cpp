#include "test_harness.hpp"

#include <abc/config.hpp>
#include <abc/i18n.hpp>
#include <abc/memory.hpp>
#include <abc/memory_files.hpp>
#include <abc/module_memory_service.hpp>
#include <abc/pattern.hpp>
#include <abc/pattern_service.hpp>
#include <abc/reliable_storage.hpp>
#include <abc/signature_updater.hpp>
#include <abc/structured_logger.hpp>

#include <Windows.h>

#include <array>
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

// ---------------------------------------------------------------------------
// 1. CoreMemoryServices + Pattern parsing & live section scan
// ---------------------------------------------------------------------------
ABC_TEST(memory_services_and_pattern_scan) {
    const auto mem_svc = CreateCoreMemoryServices();
    REQUIRE(mem_svc.memory != nullptr);
    REQUIRE(mem_svc.patterns != nullptr);

    wchar_t exe_buf[MAX_PATH]{};
    REQUIRE(GetModuleFileNameW(nullptr, exe_buf, MAX_PATH) > 0);
    const auto exe_name = fs::path(exe_buf).filename().wstring();
    const auto mod = mem_svc.memory->FindModule(exe_name);
    REQUIRE(mod.has_value());
    REQUIRE(mod->base != 0 && mod->size > 0);

    const auto sections = mem_svc.memory->EnumerateSections(*mod);
    REQUIRE(!sections.empty());

    // Safe read/write on owned buffer
    std::array<std::uint8_t, 32> buf{};
    for (std::size_t i = 0; i < buf.size(); ++i) buf[i] = static_cast<std::uint8_t>(0xA0 + i);
    const auto got = mem::ReadMemory(reinterpret_cast<std::uintptr_t>(buf.data()), buf.size());
    REQUIRE(got.has_value() && got->size() == buf.size());
    REQUIRE(std::memcmp(got->data(), buf.data(), buf.size()) == 0);

    // Pattern parse + wildcard multi-match
    const auto pat = mem::Pattern::Parse("A4 ?? A6 ?? A8");
    REQUIRE(pat.Size() == 5);
    const auto offsets = pat.FindAll(buf, 4);
    REQUIRE(offsets.size() == 1 && offsets[0] == 4);
}

// ---------------------------------------------------------------------------
// 2. ReliableStorage atomic write/read/replace/delete & path confinement
// ---------------------------------------------------------------------------
ABC_TEST(reliable_storage_atomic_and_confinement) {
    Sandbox sb("abc-storage");
    fs::create_directories(sb.root / "nested");
    ReliableStorage storage(sb.root.wstring());
    REQUIRE(storage.InitializationResult().ok());

    const std::string payload1 = "hello-reliable-v1";
    const auto bytes1 = std::as_bytes(std::span<const char>(payload1.data(), payload1.size()));
    REQUIRE(storage.WriteAtomic(L"nested\\state.bin", bytes1).ok());

    const auto read1 = storage.Read(L"nested\\state.bin", 1024);
    REQUIRE(read1.ok() && read1.bytes.size() == payload1.size());
    REQUIRE(std::memcmp(read1.bytes.data(), payload1.data(), payload1.size()) == 0);

    // Atomic overwrite
    const std::string payload2 = "updated-v2";
    const auto bytes2 = std::as_bytes(std::span<const char>(payload2.data(), payload2.size()));
    REQUIRE(storage.WriteAtomic(L"nested\\state.bin", bytes2).ok());
    const auto read2 = storage.Read(L"nested\\state.bin", 1024);
    REQUIRE(read2.ok() && read2.bytes.size() == payload2.size());
    REQUIRE(std::memcmp(read2.bytes.data(), payload2.data(), payload2.size()) == 0);

    // Path traversal outside root must be rejected
    const auto escaped = storage.WriteAtomic(L"..\\escape.bin", bytes2);
    REQUIRE(!escaped.ok());

    // Size limit enforcement
    const auto too_small = storage.Read(L"nested\\state.bin", 4);
    REQUIRE(!too_small.ok() && too_small.result.error == StorageError::SizeLimitExceeded);

    REQUIRE(storage.Delete(L"nested\\state.bin").ok());
}

// ---------------------------------------------------------------------------
// 3. StructuredLogger JSONL output, rotation, ring snapshot & graceful stop
// ---------------------------------------------------------------------------
ABC_TEST(structured_logger_jsonl_rotation_and_ring) {
    Sandbox sb("abc-logger");
    const auto log_path = sb.root / "runtime.jsonl";

    StructuredLoggerOptions opts{};
    opts.ring_capacity = 16;
    opts.max_file_size_bytes = 512;
    opts.retained_archive_count = 2;
    opts.flush_interval = 20ms;

    StructuredLogger logger(opts);
    REQUIRE(logger.Start(log_path));
    for (int i = 0; i < 20; ++i) {
        LogDetails details{};
        details.thread_domain = LogThreadDomain::Worker;
        details.event_id = "test.event";
        details.fields.push_back({"seq", std::to_string(i)});
        REQUIRE(logger.Log(LogLevel::Info, "integration", "structured payload line " + std::to_string(i),
                           std::move(details)));
    }
    REQUIRE(logger.Flush(3000ms));
    const auto ring = logger.RingSnapshot();
    REQUIRE(ring.size() == 16);
    REQUIRE(logger.Stop());
    REQUIRE(fs::exists(log_path));
    REQUIRE(fs::exists(sb.root / "runtime.jsonl.1"));
}

// ---------------------------------------------------------------------------
// 4. i18n catalog parsing, placeholder validation & whole-catalog fallback
// ---------------------------------------------------------------------------
ABC_TEST(i18n_catalog_translation_and_fallback) {
    const std::string valid_json = R"({
        "schemaVersion": 1,
        "locale": "zh-CN",
        "messages": {
            "window.title": "测试窗口",
            "status.count": "已加载 {0} 项"
        }
    })";
    const auto loaded = ParsePluginCatalog(Locale::ZhCn, valid_json);
    REQUIRE(loaded.catalog != nullptr && !loaded.used_english_fallback);

    const auto t1 = loaded.catalog->Translate("window.title", "Test Window", {});
    REQUIRE(!t1.used_english_fallback && t1.text == "测试窗口");

    const std::array<std::string_view, 1> args{"42"};
    const auto t2 = loaded.catalog->Translate("status.count", "Loaded {0} items", args);
    REQUIRE(!t2.used_english_fallback && t2.text == "已加载 42 项");

    // Placeholder mismatch silently falls back to English
    const auto mismatch = loaded.catalog->Translate("status.count", "Loaded {0} of {1}", args);
    REQUIRE(mismatch.used_english_fallback);

    // Malformed entry invalidates entire catalog
    const std::string invalid_json = R"({
        "schemaVersion": 1,
        "locale": "zh-CN",
        "messages": {
            "ok.key": "正常",
            "bad.brace": "未转义 { 花括号"
        }
    })";
    const auto bad = ParsePluginCatalog(Locale::ZhCn, invalid_json);
    REQUIRE(bad.used_english_fallback);
}

// ---------------------------------------------------------------------------
// 5. SignatureUpdater learn -> persist -> anchor recovery & ResolveLayout
// ---------------------------------------------------------------------------
ABC_TEST(signature_updater_learn_recover_and_layout) {
    // Part A: Learn + reload from disk + recover across mutated E8 rel32 displacement
    {
        std::vector<std::uint8_t> code(0x600, 0xCC);
        const auto base = reinterpret_cast<std::uintptr_t>(code.data());

        const std::array<std::uint8_t, 36> callee_a{
            0x48, 0x89, 0x5C, 0x24, 0x08, 0x57, 0x48, 0x83, 0xEC, 0x20,
            0x8B, 0xFA, 0x48, 0x8B, 0xD9, 0x48, 0x83, 0xC0, 0x05,
            0x48, 0x85, 0xC0, 0x48, 0x03, 0xC3, 0x48, 0x8B, 0xC3, 0x33, 0xD2,
            0x48, 0x83, 0xC4, 0x20, 0x5F, 0xC3};
        const std::array<std::uint8_t, 36> callee_b{
            0x48, 0x89, 0x74, 0x24, 0x10, 0x55, 0x48, 0x83, 0xEC, 0x30,
            0x8B, 0xF1, 0x48, 0x8B, 0xEA, 0x48, 0x83, 0xE8, 0x07,
            0x48, 0x85, 0xF6, 0x48, 0x2B, 0xC5, 0x48, 0x8B, 0xC5, 0x33, 0xC9,
            0x48, 0x83, 0xC4, 0x30, 0x5D, 0xC3};
        std::memcpy(code.data() + 0x300, callee_a.data(), callee_a.size());
        std::memcpy(code.data() + 0x380, callee_b.data(), callee_b.size());

        auto write_caller = [&](std::size_t at, std::size_t callee_off) {
            const std::array<std::uint8_t, 44> tmpl{
                0x48, 0x89, 0x5C, 0x24, 0x08,
                0x48, 0x89, 0x74, 0x24, 0x10,
                0x57,
                0x48, 0x83, 0xEC, 0x20,
                0x48, 0x8B, 0xD9,
                0x48, 0x8B, 0xF2,
                0xE8, 0x00, 0x00, 0x00, 0x00,
                0x48, 0x8B, 0xC3,
                0x48, 0x03, 0xC6,
                0x48, 0x8B, 0x5C, 0x24, 0x30,
                0x48, 0x83, 0xC4, 0x20,
                0x5F, 0xC3, 0xCC};
            std::memcpy(code.data() + at, tmpl.data(), tmpl.size());
            const std::int32_t disp = static_cast<std::int32_t>(callee_off - (at + 21 + 5));
            std::memcpy(code.data() + at + 22, &disp, 4);
        };
        write_caller(0x20, 0x300);
        write_caller(0x120, 0x380);

        mem::ModuleInfo mod{L"Synth.exe", L"Synth.exe", base, code.size()};
        mem::SectionInfo sec{".text", base, code.size(), IMAGE_SCN_MEM_READ | IMAGE_SCN_MEM_EXECUTE};
        SignatureScanContext ctx{
            mod, sec,
            [&](std::uintptr_t addr, void* dst, std::size_t sz) {
                if (addr < base || addr + sz > base + code.size()) return false;
                std::memcpy(dst, code.data() + (addr - base), sz);
                return true;
            },
            [&](std::string_view pat, std::size_t limit) {
                const auto parsed = mem::Pattern::Parse(pat);
                std::vector<std::uintptr_t> out;
                for (auto off : parsed.FindAll(code, limit)) out.push_back(base + off);
                return out;
            },
            [&](std::span<const std::string_view> pats, std::size_t limit) {
                std::vector<std::vector<std::uintptr_t>> out;
                for (auto p : pats) {
                    const auto parsed = mem::Pattern::Parse(p);
                    std::vector<std::uintptr_t> hits;
                    for (auto off : parsed.FindAll(code, limit)) hits.push_back(base + off);
                    out.push_back(std::move(hits));
                }
                return out;
            }};

        Sandbox sb("abc-sig-upd");
        const auto store = sb.root / "signatures";
        const std::string orig_pat = BytesToHex(code.data() + 0x20, 43);
        {
            SignatureUpdater upd(store);
            const auto err = upd.Learn(ctx, "test-anchor-contract", orig_pat, base + 0x20, {}, true);
            CHECK_MSG(err.empty(), err);
        }
        {
            SignatureUpdater upd2(store);
            std::memcpy(code.data() + 0x340, callee_a.data(), callee_a.size());
            const std::int32_t new_disp = static_cast<std::int32_t>(0x340 - (0x20 + 21 + 5));
            std::memcpy(code.data() + 0x20 + 22, &new_disp, 4);
            const auto rec = upd2.Recover(ctx, "test-anchor-contract", orig_pat);
            CHECK_MSG(rec.instruction == base + 0x20, rec.diagnostic);
        }
    }

    // Part B: Multi-witness ResolveLayout using scan_batch
    {
        std::vector<std::uint8_t> code(0x200, 0x90);
        const auto base = reinterpret_cast<std::uintptr_t>(code.data());
        // >= 20 bytes each so witnesses pass minimum-length validation
        const std::array<std::uint8_t, 20> w1{
            0x48, 0x89, 0x51, 0x18,
            0x88, 0x41, 0x20,
            0x48, 0x83, 0xC0, 0x01,
            0x48, 0x85, 0xC0,
            0x74, 0x02,
            0x33, 0xD2,
            0x90, 0xC3};
        const std::array<std::uint8_t, 20> w2{
            0x48, 0x8B, 0x41, 0x18,
            0x8A, 0x41, 0x20,
            0x48, 0x83, 0xC0, 0x02,
            0x48, 0x85, 0xC0,
            0x74, 0x02,
            0x33, 0xC9,
            0x90, 0xC3};
        std::memcpy(code.data() + 0x20, w1.data(), w1.size());
        std::memcpy(code.data() + 0x80, w2.data(), w2.size());

        bool batch_called = false;
        mem::ModuleInfo mod{L"Synth.exe", L"Synth.exe", base, code.size()};
        mem::SectionInfo sec{".text", base, code.size(), IMAGE_SCN_MEM_READ | IMAGE_SCN_MEM_EXECUTE};
        SignatureScanContext ctx{
            mod, sec,
            [&](std::uintptr_t addr, void* dst, std::size_t sz) {
                if (addr < base || addr + sz > base + code.size()) return false;
                std::memcpy(dst, code.data() + (addr - base), sz);
                return true;
            },
            [&](std::string_view pat, std::size_t limit) {
                const auto parsed = mem::Pattern::Parse(pat);
                std::vector<std::uintptr_t> out;
                for (auto off : parsed.FindAll(code, limit)) out.push_back(base + off);
                return out;
            },
            [&](std::span<const std::string_view> pats, std::size_t limit) {
                batch_called = true;
                std::vector<std::vector<std::uintptr_t>> out;
                for (auto p : pats) {
                    const auto parsed = mem::Pattern::Parse(p);
                    std::vector<std::uintptr_t> hits;
                    for (auto off : parsed.FindAll(code, limit)) hits.push_back(base + off);
                    out.push_back(std::move(hits));
                }
                return out;
            }};

        Sandbox sb("abc-sig-layout");
        SignatureUpdater upd(sb.root / "layout");
        SignatureLayoutDefinition def{};
        def.fields.push_back({"ptr", 0x18, 8});
        def.fields.push_back({"flag", 0x20, 1});
        def.witnesses.push_back({"w1", BytesToHex(w1.data(), w1.size()), {{0, 0, 8, 2}, {1, 0, 1, 2}}});
        def.witnesses.push_back({"w2", BytesToHex(w2.data(), w2.size()), {{0, 0, 8, 1}, {1, 0, 1, 1}}});
        const auto res = upd.ResolveLayout(ctx, def);
        REQUIRE(batch_called);
        CHECK_MSG(res.Ok() && res.offsets.size() == 2 && res.offsets[0] == 0x18 && res.offsets[1] == 0x20,
                  res.diagnostic);
    }
}

// ---------------------------------------------------------------------------
// 6. AnalyzerConfig INI loading + MemoryFileSet virtual file registration
// ---------------------------------------------------------------------------
ABC_TEST(analyzer_config_and_memory_files) {
    Sandbox sb("abc-ini");
    const auto ini_path = sb.root / "test.ini";
    WriteFile(ini_path, "[Platform]\r\nEnabled=0\r\nVisible=1\r\n");

    const auto cfg = AnalyzerConfig::Load(ini_path);
    REQUIRE(cfg.platform_enabled == false);
    REQUIRE(cfg.platform_visible == true);

    // MemoryFileSet virtual read-only registration
    auto payload = std::make_shared<std::vector<std::uint8_t>>(std::initializer_list<std::uint8_t>{'A', 'B', 'C', '!'});
    const fs::path vdir = MemoryFileDirectory(sb.root);
    const fs::path vfile = vdir / "virtual.bin";
    {
        MemoryFileSet set({MemoryFile{vfile, payload, *payload}});
        const auto found = FindMemoryFile(vfile);
        REQUIRE(found.has_value() && found->bytes.size() == 4 && found->bytes[3] == '!');
    }
    REQUIRE(!FindMemoryFile(vfile).has_value());
}

}  // namespace

ABC_TEST_MAIN()
