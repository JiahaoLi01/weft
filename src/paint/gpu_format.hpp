#pragma once

#include <algorithm>
#include <bit>
#include <cstddef>
#include <cstdint>
#include <limits>
#include <span>
#include <vector>

// Block-compressed GPU texture formats for page images (encoded sRGB premultiplied UNORM, as weft-cook writes into
// KTX2). Shared by the paint IR, KTX2 codec, scene preparer, render backends and offline cooker.
namespace weft::paint {
    enum class GpuFormat : std::uint8_t {
        None = 0,
        // BCn (Desktop / Console / macOS Metal): 4x4 texel blocks.
        Bc1Unorm, // VK_FORMAT_BC1_RGBA_UNORM_BLOCK (133), 8 bytes/block
        Bc3Unorm, // VK_FORMAT_BC3_UNORM_BLOCK (137), 16 bytes/block
        Bc7Unorm, // VK_FORMAT_BC7_UNORM_BLOCK (145), 16 bytes/block
        // ASTC LDR (iOS / Android Vulkan / Apple Silicon Metal): 16 bytes/block.
        Astc4x4Unorm, // VK_FORMAT_ASTC_4x4_UNORM_BLOCK (157)
        Astc6x6Unorm, // VK_FORMAT_ASTC_6x6_UNORM_BLOCK (165)
        Astc8x8Unorm  // VK_FORMAT_ASTC_8x8_UNORM_BLOCK (171)
    };

    struct GpuFormatInfo {
        std::uint32_t block_width{};
        std::uint32_t block_height{};
        std::uint32_t block_bytes{};
        std::uint32_t vk_format{};
        const char* name{};
        bool is_bc{};
        bool is_astc{};
    };

    inline constexpr GpuFormatInfo gpu_format_info(GpuFormat format) noexcept {
        switch (format) {
            case GpuFormat::Bc1Unorm:
                return {4, 4, 8, 133, "BC1_UNORM", true, false};
            case GpuFormat::Bc3Unorm:
                return {4, 4, 16, 137, "BC3_UNORM", true, false};
            case GpuFormat::Bc7Unorm:
                return {4, 4, 16, 145, "BC7_UNORM", true, false};
            case GpuFormat::Astc4x4Unorm:
                return {4, 4, 16, 157, "ASTC_4x4_UNORM", false, true};
            case GpuFormat::Astc6x6Unorm:
                return {6, 6, 16, 165, "ASTC_6x6_UNORM", false, true};
            case GpuFormat::Astc8x8Unorm:
                return {8, 8, 16, 171, "ASTC_8x8_UNORM", false, true};
            case GpuFormat::None:
            default:
                return {0, 0, 0, 0, "None", false, false};
        }
    }

    inline constexpr GpuFormat gpu_format_from_vk(std::uint32_t vk_format) noexcept {
        switch (vk_format) {
            case 133:
                return GpuFormat::Bc1Unorm;
            case 137:
                return GpuFormat::Bc3Unorm;
            case 145:
                return GpuFormat::Bc7Unorm;
            case 157:
                return GpuFormat::Astc4x4Unorm;
            case 165:
                return GpuFormat::Astc6x6Unorm;
            case 171:
                return GpuFormat::Astc8x8Unorm;
            default:
                return GpuFormat::None;
        }
    }

    inline constexpr bool gpu_format_is_srgb_vk(std::uint32_t vk_format) noexcept {
        switch (vk_format) {
            case 132: // VK_FORMAT_BC1_RGB_SRGB_BLOCK
            case 134: // VK_FORMAT_BC1_RGBA_SRGB_BLOCK
            case 138: // VK_FORMAT_BC3_SRGB_BLOCK
            case 146: // VK_FORMAT_BC7_SRGB_BLOCK
            case 158: // VK_FORMAT_ASTC_4x4_SRGB_BLOCK
            case 166: // VK_FORMAT_ASTC_6x6_SRGB_BLOCK
            case 172: // VK_FORMAT_ASTC_8x8_SRGB_BLOCK
                return true;
            default:
                return false;
        }
    }

    inline constexpr std::uint32_t gpu_format_blocks(std::uint32_t pixels, std::uint32_t block) noexcept {
        if (!pixels || !block) {
            return 0;
        }
        return (pixels - 1u) / block + 1u;
    }

    inline constexpr std::size_t gpu_format_row_bytes(GpuFormat format, std::uint32_t width) noexcept {
        const auto info = gpu_format_info(format);
        if (!info.block_width || !width) {
            return 0;
        }
        const std::size_t bx = gpu_format_blocks(width, info.block_width);
        if (bx > (std::numeric_limits<std::size_t>::max)() / info.block_bytes) {
            return 0;
        }
        return bx * info.block_bytes;
    }

    inline constexpr std::uint32_t gpu_format_row_count(GpuFormat format, std::uint32_t height) noexcept {
        const auto info = gpu_format_info(format);
        return gpu_format_blocks(height, info.block_height);
    }

    // Exact byte size of one mip level of width x height texels; 0 on invalid arguments or overflow.
    inline constexpr std::size_t gpu_format_level_bytes(GpuFormat format, std::uint32_t width,
                                                        std::uint32_t height) noexcept {
        const auto row = gpu_format_row_bytes(format, width);
        const auto rows = std::size_t(gpu_format_row_count(format, height));
        if (!row || !rows || rows > (std::numeric_limits<std::size_t>::max)() / row) {
            return 0;
        }
        return row * rows;
    }

    // Maximum full mipmap chain length for width x height (down to 1 x 1).
    inline constexpr std::uint32_t gpu_format_max_mip_levels(std::uint32_t width, std::uint32_t height) noexcept {
        if (!width || !height) {
            return 0;
        }
        return std::uint32_t(std::bit_width(std::max(width, height)));
    }

    inline bool gpu_format_valid_levels(GpuFormat format, std::uint32_t width, std::uint32_t height,
                                        std::span<const std::uint8_t> level0,
                                        const std::vector<std::vector<std::uint8_t>>& mips) noexcept {
        if (format == GpuFormat::None || !width || !height) {
            return false;
        }
        const auto max_levels = gpu_format_max_mip_levels(width, height);
        if (1u + mips.size() > max_levels) {
            return false;
        }
        const auto want0 = gpu_format_level_bytes(format, width, height);
        if (!want0 || level0.size() != want0) {
            return false;
        }
        std::uint32_t lw = width;
        std::uint32_t lh = height;
        for (const auto& mip : mips) {
            lw = std::max<std::uint32_t>(1, lw / 2);
            lh = std::max<std::uint32_t>(1, lh / 2);
            const auto want = gpu_format_level_bytes(format, lw, lh);
            if (!want || mip.size() != want) {
                return false;
            }
        }
        return true;
    }
} // namespace weft::paint
