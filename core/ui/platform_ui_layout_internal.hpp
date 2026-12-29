#pragma once

#include <abc/platform_ui_layout.hpp>

ABC_NAMESPACE_BEGIN

// Both render paths can reuse an earlier sticker's immutable texture. The
// public layout API still supplies independently editable RGBA buffers.
[[nodiscard]] PlatformUiLayoutSnapshot PreparePlatformUiLayout(
    const std::filesystem::path& root, const std::filesystem::path& layout_path,
    std::uint64_t revision, std::vector<std::size_t>* sticker_sources) noexcept;

ABC_NAMESPACE_END
