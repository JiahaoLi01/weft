#include "view/view_image_ktx2.hpp"

#include <algorithm>
#include <array>
#include <cstring>
#include <limits>
#include <stdexcept>
#include <utility>

namespace weft::view_codecs {
    namespace {
        constexpr std::uint8_t ktx2_identifier[12]{0xAB, 0x4B, 0x54, 0x58, 0x20, 0x32,
                                                   0x30, 0xBB, 0x0D, 0x0A, 0x1A, 0x0A};
        constexpr std::size_t ktx2_header_bytes = 80;
        constexpr std::size_t ktx2_level_entry_bytes = 24;
        constexpr std::size_t ktx2_level_alignment = 16;

        // Khronos Data Format Specification 1.3 constants.
        constexpr std::uint32_t khr_df_vendor_khronos = 0;
        constexpr std::uint32_t khr_df_descriptor_basic = 0;
        constexpr std::uint32_t khr_df_version_1_3 = 2;
        constexpr std::uint32_t khr_df_primaries_bt709 = 1;
        constexpr std::uint32_t khr_df_transfer_linear = 1;
        constexpr std::uint32_t khr_df_transfer_srgb = 2;
        constexpr std::uint32_t khr_df_flag_alpha_premultiplied = 1;
        constexpr std::uint32_t khr_df_model_bc1a = 128;
        constexpr std::uint32_t khr_df_model_bc3 = 130;
        constexpr std::uint32_t khr_df_model_bc7 = 134;
        constexpr std::uint32_t khr_df_model_astc = 162;

        std::uint32_t read_u32(std::span<const std::uint8_t> bytes, std::size_t at) noexcept {
            return std::uint32_t(bytes[at]) | (std::uint32_t(bytes[at + 1]) << 8) |
                   (std::uint32_t(bytes[at + 2]) << 16) | (std::uint32_t(bytes[at + 3]) << 24);
        }

        std::uint64_t read_u64(std::span<const std::uint8_t> bytes, std::size_t at) noexcept {
            return std::uint64_t(read_u32(bytes, at)) | (std::uint64_t(read_u32(bytes, at + 4)) << 32);
        }

        void write_u32(std::vector<std::uint8_t>& out, std::uint32_t v) {
            out.push_back(std::uint8_t(v & 0xFFu));
            out.push_back(std::uint8_t((v >> 8) & 0xFFu));
            out.push_back(std::uint8_t((v >> 16) & 0xFFu));
            out.push_back(std::uint8_t((v >> 24) & 0xFFu));
        }

        void write_u64(std::vector<std::uint8_t>& out, std::uint64_t v) {
            write_u32(out, std::uint32_t(v & 0xFFFFFFFFull));
            write_u32(out, std::uint32_t(v >> 32));
        }

        bool range_in_bounds(std::uint64_t offset, std::uint64_t length, std::size_t total) noexcept {
            return offset <= total && length <= total - offset;
        }

        std::size_t align_up(std::size_t value, std::size_t alignment) noexcept {
            return (value + alignment - 1) / alignment * alignment;
        }

        std::string size_text(std::uint32_t w, std::uint32_t h) {
            return std::to_string(w) + " x " + std::to_string(h);
        }

        std::vector<std::uint8_t> build_dfd(paint::GpuFormat format) {
            const auto info = paint::gpu_format_info(format);
            std::uint32_t model{};
            switch (format) {
                case paint::GpuFormat::Bc1Unorm:
                    model = khr_df_model_bc1a;
                    break;
                case paint::GpuFormat::Bc3Unorm:
                    model = khr_df_model_bc3;
                    break;
                case paint::GpuFormat::Bc7Unorm:
                    model = khr_df_model_bc7;
                    break;
                case paint::GpuFormat::Astc4x4Unorm:
                case paint::GpuFormat::Astc6x6Unorm:
                case paint::GpuFormat::Astc8x8Unorm:
                    model = khr_df_model_astc;
                    break;
                default:
                    throw std::invalid_argument("unsupported GPU format for KTX2 DFD");
            }
            const bool two_samples = format == paint::GpuFormat::Bc3Unorm;
            const std::uint32_t block_size = two_samples ? 24u + 32u : 24u + 16u;
            const std::uint32_t total_size = 4u + block_size;
            std::vector<std::uint8_t> out;
            out.reserve(total_size);
            write_u32(out, total_size);
            // Word 0: vendorId (17 bits) | descriptorType (15 bits)
            write_u32(out, khr_df_vendor_khronos | (khr_df_descriptor_basic << 17));
            // Word 1: versionNumber (16 bits) | descriptorBlockSize (16 bits)
            write_u32(out, khr_df_version_1_3 | (block_size << 16));
            // Word 2: colorModel | colorPrimaries | transferFunction | flags
            write_u32(out, model | (khr_df_primaries_bt709 << 8) | (khr_df_transfer_linear << 16) |
                               (khr_df_flag_alpha_premultiplied << 24));
            // Word 3: texelBlockDimension0..3 (stored as dim - 1)
            write_u32(out, (info.block_width - 1u) | ((info.block_height - 1u) << 8));
            // Word 4-5: bytesPlane0..7
            write_u32(out, info.block_bytes);
            write_u32(out, 0);

            const auto write_sample = [&](std::uint16_t bit_offset, std::uint8_t bit_length,
                                          std::uint8_t channel_type) {
                // Sample word 0: bitOffset (16) | bitLength (8) | channelType (8)
                write_u32(out, std::uint32_t(bit_offset) | (std::uint32_t(bit_length) << 16) |
                                   (std::uint32_t(channel_type) << 24));
                // Sample word 1: samplePosition0..3 (0)
                write_u32(out, 0);
                // Sample word 2-3: lower (0), upper (UINT32_MAX)
                write_u32(out, 0);
                write_u32(out, 0xFFFFFFFFu);
            };
            if (two_samples) {
                // BC3: 64-bit alpha block (channel 15) followed by 64-bit color block (channel 0).
                write_sample(0, 63, 15);
                write_sample(64, 63, 0);
            } else {
                const std::uint8_t bit_length = std::uint8_t(info.block_bytes * 8u - 1u);
                write_sample(0, bit_length, 0);
            }
            return out;
        }

        std::vector<std::uint8_t> build_kvd(std::string_view writer) {
            // KTX 2.0 spec §3.9: entries sorted lexicographically by UTF-8 key bytes.
            const std::array<std::pair<std::string_view, std::string_view>, 3> entries{{
                {"KTXorientation", "rd"},
                {"KTXwriter", writer.empty() ? "weft-cook" : writer},
                {"weft.colorSpace", "encoded-srgb-premultiplied"},
            }};
            std::vector<std::uint8_t> out;
            for (const auto& [key, value] : entries) {
                // Key and string values are NUL-terminated.
                const std::uint32_t length = std::uint32_t(key.size() + 1 + value.size() + 1);
                write_u32(out, length);
                out.insert(out.end(), key.begin(), key.end());
                out.push_back(0);
                out.insert(out.end(), value.begin(), value.end());
                out.push_back(0);
                while (out.size() % 4 != 0) {
                    out.push_back(0);
                }
            }
            return out;
        }
    } // namespace

    std::optional<std::string> decode_ktx2(std::span<const std::uint8_t> bytes, std::uint32_t side, std::size_t pixels,
                                           paint::Asset& out) {
        if (bytes.size() < ktx2_header_bytes || std::memcmp(bytes.data(), ktx2_identifier, 12) != 0) {
            return std::string("no KTX2 image");
        }
        const auto vk_format = read_u32(bytes, 12);
        const auto type_size = read_u32(bytes, 16);
        const auto width = read_u32(bytes, 20);
        const auto height = read_u32(bytes, 24);
        const auto depth = read_u32(bytes, 28);
        const auto layers = read_u32(bytes, 32);
        const auto faces = read_u32(bytes, 36);
        const auto level_count = read_u32(bytes, 40);
        const auto supercompression = read_u32(bytes, 44);
        const auto dfd_offset = read_u32(bytes, 48);
        const auto dfd_length = read_u32(bytes, 52);
        const auto kvd_offset = read_u32(bytes, 56);
        const auto kvd_length = read_u32(bytes, 60);
        const auto sgd_offset = read_u64(bytes, 64);
        const auto sgd_length = read_u64(bytes, 72);

        if (supercompression == 2) {
            return std::string("a Zstd-compressed KTX2 image (supercompression is not supported yet)");
        }
        if (supercompression != 0) {
            return std::string("a supercompressed KTX2 image (supercompression is not supported)");
        }
        if (sgd_length != 0 && !range_in_bounds(sgd_offset, sgd_length, bytes.size())) {
            return std::string("no KTX2 image: invalid supercompression global data range");
        }
        if (paint::gpu_format_is_srgb_vk(vk_format)) {
            return std::string("a KTX2 image with an sRGB format (page images require premultiplied encoded UNORM, as "
                               "weft-cook writes)");
        }
        const auto format = paint::gpu_format_from_vk(vk_format);
        if (format == paint::GpuFormat::None) {
            return "a KTX2 image of unsupported VkFormat " + std::to_string(vk_format);
        }
        if (type_size != 1) {
            return std::string("no KTX2 image: block-compressed format requires typeSize 1");
        }
        if (depth != 0 || layers != 0 || faces != 1) {
            return std::string("a non-2D, array or cubemap KTX2 image");
        }
        if (!width || !height || width > side || height > side || std::size_t(width) * height > pixels) {
            return "a KTX2 image of " + size_text(width, height) + " pixels, past the bounds";
        }
        const std::uint32_t stored_levels = level_count == 0 ? 1u : level_count;
        const std::uint32_t max_levels = paint::gpu_format_max_mip_levels(width, height);
        if (stored_levels > max_levels) {
            return std::string("no KTX2 image: mip level count past full chain");
        }
        const std::uint64_t index_end = ktx2_header_bytes + std::uint64_t(stored_levels) * ktx2_level_entry_bytes;
        if (index_end > bytes.size()) {
            return std::string("no KTX2 image: truncated level index");
        }

        // Validate Data Format Descriptor (DFD): must declare premultiplied alpha and linear transfer (UNORM).
        if (dfd_length < 28 || !range_in_bounds(dfd_offset, dfd_length, bytes.size())) {
            return std::string("no KTX2 image: missing or truncated data format descriptor");
        }
        const auto dfd_total = read_u32(bytes, dfd_offset);
        if (dfd_total < 28 || dfd_total > dfd_length) {
            return std::string("no KTX2 image: invalid data format descriptor size");
        }
        const auto word0 = read_u32(bytes, dfd_offset + 4);
        const auto word1 = read_u32(bytes, dfd_offset + 8);
        const auto word2 = read_u32(bytes, dfd_offset + 12);
        const auto vendor = word0 & 0x1FFFFu;
        const auto desc_type = (word0 >> 17) & 0x7FFFu;
        const auto version = word1 & 0xFFFFu;
        const auto block_size = word1 >> 16;
        if (vendor != khr_df_vendor_khronos || desc_type != khr_df_descriptor_basic || version != khr_df_version_1_3 ||
            block_size < 24 || 4u + block_size > dfd_total) {
            return std::string("no KTX2 image: unsupported data format descriptor");
        }
        const auto transfer = (word2 >> 16) & 0xFFu;
        const auto flags = (word2 >> 24) & 0xFFu;
        if (transfer == khr_df_transfer_srgb) {
            return std::string("a KTX2 image with an sRGB transfer function (page images require encoded UNORM)");
        }
        if ((flags & khr_df_flag_alpha_premultiplied) == 0) {
            return std::string("a KTX2 image without premultiplied alpha (page images require premultiplied encoded "
                               "UNORM, as weft-cook writes)");
        }

        // Validate Key/Value Data if present (reject bottom-up orientations so sampling stays top-left).
        if (kvd_length > 0) {
            if (!range_in_bounds(kvd_offset, kvd_length, bytes.size())) {
                return std::string("no KTX2 image: truncated key/value data");
            }
            std::size_t pos = kvd_offset;
            const std::size_t kvd_end = std::size_t(kvd_offset) + kvd_length;
            while (pos < kvd_end) {
                if (kvd_end - pos < 4) {
                    return std::string("no KTX2 image: truncated key/value entry");
                }
                const auto entry_len = read_u32(bytes, pos);
                pos += 4;
                if (entry_len == 0 || entry_len > kvd_end - pos) {
                    return std::string("no KTX2 image: invalid key/value entry length");
                }
                const auto entry = bytes.subspan(pos, entry_len);
                const auto nul = std::find(entry.begin(), entry.end(), std::uint8_t{0});
                if (nul != entry.end()) {
                    const std::string_view key(reinterpret_cast<const char*>(entry.data()),
                                                 std::size_t(nul - entry.begin()));
                    if (key == "KTXorientation") {
                        const auto val_offset = std::size_t(nul - entry.begin()) + 1;
                        if (val_offset < entry.size()) {
                            const auto val_end = std::find(entry.begin() + std::ptrdiff_t(val_offset), entry.end(),
                                                           std::uint8_t{0});
                            const std::string_view value(reinterpret_cast<const char*>(entry.data() + val_offset),
                                                         std::size_t(val_end - (entry.begin() +
                                                                                std::ptrdiff_t(val_offset))));
                            if (value != "rd") {
                                return "a KTX2 image with unsupported orientation '" + std::string(value) +
                                       "' (expected 'rd')";
                            }
                        }
                    }
                }
                pos += align_up(entry_len, 4);
            }
        }

        // Parse level index and copy compressed block payloads.
        std::vector<std::uint8_t> level0;
        std::vector<std::vector<std::uint8_t>> mips;
        mips.reserve(stored_levels > 1 ? stored_levels - 1 : 0);
        std::uint32_t lw = width;
        std::uint32_t lh = height;
        for (std::uint32_t level = 0; level < stored_levels; ++level) {
            const std::size_t at = ktx2_header_bytes + std::size_t(level) * ktx2_level_entry_bytes;
            const auto offset = read_u64(bytes, at);
            const auto byte_length = read_u64(bytes, at + 8);
            const auto uncompressed_length = read_u64(bytes, at + 16);
            const auto expected = paint::gpu_format_level_bytes(format, lw, lh);
            if (!expected || byte_length != expected || uncompressed_length != expected ||
                !range_in_bounds(offset, byte_length, bytes.size())) {
                return "no KTX2 image: invalid level " + std::to_string(level) + " payload";
            }
            const auto slice = bytes.subspan(std::size_t(offset), std::size_t(byte_length));
            if (level == 0) {
                level0.assign(slice.begin(), slice.end());
            } else {
                mips.emplace_back(slice.begin(), slice.end());
            }
            lw = std::max<std::uint32_t>(1, lw / 2);
            lh = std::max<std::uint32_t>(1, lh / 2);
        }

        out = {};
        out.width = width;
        out.height = height;
        out.encoding = paint::Encoding::GpuCompressed;
        out.gpu_format = format;
        out.bytes = std::move(level0);
        out.mips = std::move(mips);
        return std::nullopt;
    }

    std::vector<std::uint8_t> encode_ktx2(paint::GpuFormat format, std::uint32_t width, std::uint32_t height,
                                          std::span<const std::span<const std::uint8_t>> levels,
                                          std::string_view writer) {
        const auto info = paint::gpu_format_info(format);
        if (format == paint::GpuFormat::None || !width || !height || levels.empty()) {
            throw std::invalid_argument("invalid KTX2 format, dimensions or empty levels");
        }
        const auto max_levels = paint::gpu_format_max_mip_levels(width, height);
        if (levels.size() > max_levels) {
            throw std::invalid_argument("KTX2 level count exceeds full mip chain");
        }
        std::uint32_t lw = width;
        std::uint32_t lh = height;
        for (std::size_t i = 0; i < levels.size(); ++i) {
            const auto expected = paint::gpu_format_level_bytes(format, lw, lh);
            if (!expected || levels[i].size() != expected) {
                throw std::invalid_argument("KTX2 level byte size mismatch");
            }
            lw = std::max<std::uint32_t>(1, lw / 2);
            lh = std::max<std::uint32_t>(1, lh / 2);
        }

        const auto dfd = build_dfd(format);
        const auto kvd = build_kvd(writer);

        const std::size_t level_index_offset = ktx2_header_bytes;
        const std::size_t dfd_offset = level_index_offset + levels.size() * ktx2_level_entry_bytes;
        const std::size_t kvd_offset = dfd_offset + dfd.size();
        // KTX2 spec §3.10: level data starts aligned to lcm(texelBlockSize, 4) (16 bytes satisfies all supported formats),
        // stored from smallest level (levels.size() - 1) to largest level (0).
        std::size_t cursor = align_up(kvd_offset + kvd.size(), ktx2_level_alignment);
        std::vector<std::uint64_t> offsets(levels.size(), 0);
        for (std::size_t i = levels.size(); i-- > 0;) {
            cursor = align_up(cursor, ktx2_level_alignment);
            offsets[i] = cursor;
            cursor += levels[i].size();
        }

        std::vector<std::uint8_t> out;
        out.reserve(cursor);
        // Header (80 bytes)
        out.insert(out.end(), std::begin(ktx2_identifier), std::end(ktx2_identifier));
        write_u32(out, info.vk_format);
        write_u32(out, 1); // typeSize = 1 for block-compressed formats
        write_u32(out, width);
        write_u32(out, height);
        write_u32(out, 0); // pixelDepth
        write_u32(out, 0); // layerCount
        write_u32(out, 1); // faceCount
        write_u32(out, std::uint32_t(levels.size()));
        write_u32(out, 0); // supercompressionScheme = None
        write_u32(out, std::uint32_t(dfd_offset));
        write_u32(out, std::uint32_t(dfd.size()));
        write_u32(out, kvd.empty() ? 0u : std::uint32_t(kvd_offset));
        write_u32(out, std::uint32_t(kvd.size()));
        write_u64(out, 0); // sgdByteOffset
        write_u64(out, 0); // sgdByteLength

        // Level index (level 0 .. N-1)
        for (std::size_t i = 0; i < levels.size(); ++i) {
            write_u64(out, offsets[i]);
            write_u64(out, levels[i].size());
            write_u64(out, levels[i].size());
        }

        // DFD & KVD
        out.insert(out.end(), dfd.begin(), dfd.end());
        out.insert(out.end(), kvd.begin(), kvd.end());

        // Level payloads (smallest to largest)
        for (std::size_t i = levels.size(); i-- > 0;) {
            while (out.size() < offsets[i]) {
                out.push_back(0);
            }
            out.insert(out.end(), levels[i].begin(), levels[i].end());
        }
        return out;
    }
} // namespace weft::view_codecs
