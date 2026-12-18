#pragma once
#include <abc/brand_config.hpp>
#include <cstdint>
#include <string>
#include <vector>
ABC_NAMESPACE_BEGIN
namespace unity {
[[nodiscard]] std::vector<std::string> SplitMethodImageFilter(const char* text, std::uint32_t size);
} // namespace unity
ABC_NAMESPACE_END
