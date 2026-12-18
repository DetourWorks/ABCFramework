#pragma once
#include <abc/brand_config.hpp>
#include <array>
#include <cstdint>
#include <filesystem>
#include <memory>
#include <span>
#include <string>
#include <vector>
ABC_NAMESPACE_BEGIN
namespace ue5 {
enum class ModContainerPart {
    Pak,
    Utoc,
    Ucas
};
enum class ModContainerSeedMix : std::uint8_t {
    XorTail,
    ByteSwapAddTail
};
struct ModContainerKeyStep {
    std::uint32_t word{};
    std::uint64_t value{}, bias{};
    int shift{}, mask_shift{};
    ModContainerSeedMix seed_mix{};
};
struct ModContainerKeyFinish {
    std::uint32_t word{};
    std::uint64_t value{}, bias{};
    int shift{};
};
struct ModContainerFormat {
    std::string extension;
    std::array<std::uint8_t, 8> magic{};
    std::string error_label;
    std::vector<ModContainerKeyStep> key_steps;
    std::vector<ModContainerKeyFinish> key_finish;
};
// Validates the whole authenticated container before publishing any section.
class ModContainerView final {
  public:
    ModContainerView(const std::filesystem::path &, const ModContainerFormat &);
    [[nodiscard]] std::span<const std::uint8_t> Bytes(ModContainerPart) const;

  private:
    std::shared_ptr<const void> storage_;
    std::array<std::span<const std::uint8_t>, 3> parts_;
};
} // namespace ue5
ABC_NAMESPACE_END
