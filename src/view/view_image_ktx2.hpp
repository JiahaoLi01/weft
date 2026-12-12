#pragma once

#include "paint/display_list.hpp"
#include "paint/gpu_format.hpp"

#include <cstddef>
#include <cstdint>
#include <optional>
#include <span>
#include <string>
#include <string_view>
#include <vector>

// KTX 2.0 subset reader and writer for GPU block-compressed page images (encoded sRGB premultiplied UNORM: BC1, BC3,
// BC7, ASTC 4x4/6x6/8x8, supercompressionScheme 0). Zero external dependencies.
namespace weft::view_codecs {
    // Decodes a KTX2 2D block-compressed image into out without CPU decompression. Returns why the bytes are rejected,
    // or none on success. Width/height bounds match decode_jpeg/decode_webp.
    std::optional<std::string> decode_ktx2(std::span<const std::uint8_t> bytes, std::uint32_t side, std::size_t pixels,
                                           paint::Asset& out);

    // Writes a spec-compliant KTX 2.0 binary (supercompressionScheme 0, Khronos DFD with KHR_DF_FLAG_ALPHA_PREMULTIPLIED,
    // sorted KVD with KTXorientation="rd", levels stored smallest-to-largest aligned to 16 bytes).
    // Throws std::invalid_argument on invalid format, dimensions or level byte sizes.
    std::vector<std::uint8_t> encode_ktx2(paint::GpuFormat format, std::uint32_t width, std::uint32_t height,
                                          std::span<const std::span<const std::uint8_t>> levels,
                                          std::string_view writer = "weft-cook");
} // namespace weft::view_codecs
