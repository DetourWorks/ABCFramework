#pragma once

#include <abc/brand_config.hpp>
#include <array>
#include <filesystem>
#include <memory>
#include <vector>

struct ImFontAtlas;

ABC_NAMESPACE_BEGIN

// Pin the immutable inputs while the embedded host and its plugin font jobs
// use them, even if a different context releases the global file cache.
using PreparedFontInputs = std::array<std::shared_ptr<const std::vector<unsigned char>>, 3>;
[[nodiscard]] bool PopulatePreparedPlatformUiFontAtlas(ImFontAtlas& atlas,
    const std::filesystem::path& runtime_root, PreparedFontInputs& inputs) noexcept;

ABC_NAMESPACE_END
