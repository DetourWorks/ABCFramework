#pragma once

#include <abc/brand_config.hpp>

#include <cstdint>
#include <string>
#include <string_view>

ABC_NAMESPACE_BEGIN
namespace json {

std::string Quote(std::string_view value);
std::string Quote(std::wstring_view value);
std::string Hex(std::uintptr_t value);

}  // namespace json
ABC_NAMESPACE_END
