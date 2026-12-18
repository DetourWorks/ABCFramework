#pragma once
#include <abc/brand_config.hpp>
#include <abc/plugin_ui_contracts.hpp>
ABC_NAMESPACE_BEGIN
// Reads one ordinary, non-reparse-point file into owned memory. The caller must
// resolve and confine the path to its package before calling this helper.
[[nodiscard]] UiResourceReadResult ReadUiResourceBytes(
    const std::filesystem::path& path, std::size_t maximum_bytes,
    UiResourceAllocationAdmission admission = {}) noexcept;

// Reads from an already-opened regular file handle. The handle remains owned by
// the caller and must stay live until this synchronous Worker operation returns.
[[nodiscard]] UiResourceReadResult ReadUiResourceBytesFromFileHandle(
    void* native_file_handle, std::size_t maximum_bytes,
    UiResourceAllocationAdmission admission = {}) noexcept;

// Decodes the first frame exposed by Windows WIC into straight RGBA8 pixels.
// This is synchronous CPU work for a Worker domain; it neither uploads nor
// caches a GPU resource.
[[nodiscard]] UiImageDecodeResult DecodeUiImageRgba8(
    std::span<const std::uint8_t> encoded_bytes,
    const UiImageDecodeLimits& limits = {},
    UiResourceAllocationAdmission admission = {}) noexcept;

ABC_NAMESPACE_END
