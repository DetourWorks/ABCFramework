#pragma once

#include <abc/brand_config.hpp>

#include <Windows.h>

#include <atomic>
#include <chrono>
#include <cstdio>
#include <filesystem>
#include <fstream>
#include <iostream>
#include <stdexcept>
#include <string>
#include <string_view>
#include <thread>
#include <utility>
#include <vector>

namespace abc_test {

using namespace std::chrono_literals;
namespace fs = std::filesystem;

struct CaseEntry {
    std::string name;
    void (*fn)();
};

inline std::vector<CaseEntry>& Registry() {
    static std::vector<CaseEntry> cases;
    return cases;
}

struct Registrar {
    Registrar(const char* name, void (*fn)()) {
        Registry().push_back({name, fn});
    }
};

inline std::atomic<std::uint64_t> g_checks{0};

inline void Check(bool ok, const char* file, int line, const char* expr, std::string_view detail = {}) {
    g_checks.fetch_add(1, std::memory_order_relaxed);
    if (!ok) {
        std::string msg = std::string(file) + "(" + std::to_string(line) + "): failed: " + expr;
        if (!detail.empty()) {
            msg += " [";
            msg.append(detail.data(), detail.size());
            msg += "]";
        }
        throw std::runtime_error(msg);
    }
}

class Sandbox final {
public:
    fs::path root;

    explicit Sandbox(std::string_view tag = "abc-test") {
        static std::atomic<std::uint64_t> serial{0};
        const auto pid = static_cast<unsigned long>(GetCurrentProcessId());
        const auto id = serial.fetch_add(1, std::memory_order_relaxed) + 1;
        const auto tick = static_cast<unsigned long long>(
            std::chrono::steady_clock::now().time_since_epoch().count());
        root = fs::temp_directory_path() /
            (std::string(tag) + "-" + std::to_string(pid) + "-" + std::to_string(id) + "-" + std::to_string(tick));
        std::error_code ec;
        if (!fs::create_directories(root, ec) || ec) {
            throw std::runtime_error("failed to create sandbox directory: " + root.string());
        }
    }

    ~Sandbox() {
        std::error_code ec;
        fs::remove_all(root, ec);
    }

    Sandbox(const Sandbox&) = delete;
    Sandbox& operator=(const Sandbox&) = delete;
};

inline void WriteFile(const fs::path& path, std::string_view data) {
    fs::create_directories(path.parent_path());
    std::ofstream out(path, std::ios::binary | std::ios::trunc);
    out.exceptions(std::ios::failbit | std::ios::badbit);
    out.write(data.data(), static_cast<std::streamsize>(data.size()));
}

inline std::string ReadFile(const fs::path& path) {
    std::ifstream in(path, std::ios::binary);
    if (!in) throw std::runtime_error("cannot read file: " + path.string());
    return std::string(std::istreambuf_iterator<char>(in), std::istreambuf_iterator<char>());
}

template <typename Pred>
inline bool WaitUntil(Pred&& pred, std::chrono::milliseconds timeout = 3000ms) {
    const auto deadline = std::chrono::steady_clock::now() + timeout;
    while (true) {
        if (pred()) return true;
        if (std::chrono::steady_clock::now() >= deadline) return pred();
        std::this_thread::sleep_for(2ms);
    }
}

inline int RunAll(int argc, char** argv) {
    std::string filter;
    bool list_only = false;
    for (int i = 1; i < argc; ++i) {
        const std::string_view arg(argv[i]);
        if (arg == "--list") {
            list_only = true;
        } else if (arg == "--filter" && i + 1 < argc) {
            filter = argv[++i];
        } else if (arg.rfind("--filter=", 0) == 0) {
            filter = std::string(arg.substr(9));
        }
    }
    if (list_only) {
        for (const auto& entry : Registry()) {
            std::cout << entry.name << "\n";
        }
        return 0;
    }

    std::size_t ran = 0;
    std::size_t failed = 0;
    for (const auto& entry : Registry()) {
        if (!filter.empty() && entry.name.find(filter) == std::string::npos) continue;
        ++ran;
        std::cout << "[ RUN      ] " << entry.name << std::endl;
        try {
            entry.fn();
            std::cout << "[       OK ] " << entry.name << std::endl;
        } catch (const std::exception& ex) {
            ++failed;
            std::cerr << "[  FAILED  ] " << entry.name << ": " << ex.what() << std::endl;
        } catch (...) {
            ++failed;
            std::cerr << "[  FAILED  ] " << entry.name << ": unknown exception" << std::endl;
        }
    }
    std::cout << "Summary: " << ran << " cases, " << g_checks.load() << " checks, "
              << failed << " failures" << std::endl;
    if (ran == 0) {
        std::cerr << "No test cases matched." << std::endl;
        return 2;
    }
    return failed == 0 ? 0 : 1;
}

}  // namespace abc_test

#define ABC_TEST(name)                                                                                     \
    static void abc_test_fn_##name();                                                                      \
    static ::abc_test::Registrar abc_test_reg_##name(#name, &abc_test_fn_##name);                          \
    static void abc_test_fn_##name()

#define REQUIRE(...) ::abc_test::Check(static_cast<bool>((__VA_ARGS__)), __FILE__, __LINE__, #__VA_ARGS__)
#define CHECK_MSG(expr, detail) \
    ::abc_test::Check(static_cast<bool>((expr)), __FILE__, __LINE__, #expr, (detail))
#define ABC_TEST_MAIN() \
    int main(int argc, char** argv) { return ::abc_test::RunAll(argc, argv); }
