#define NOMINMAX
#include "cook.hpp"
#include "paint/display_list.hpp"
#include "paint/gpu_format.hpp"
#include "scene/scene_native.hpp"
#include "support/check.hpp"
#include "support/png_bytes.hpp"
#include "view/view_image_ktx2.hpp"
#include "view/view_images.hpp"

#include <weft/render_backend.h>
#include <weft/render_external_texture.h>

#include <algorithm>
#include <array>
#include <cmath>
#include <cstdint>
#include <cstring>
#include <filesystem>
#include <fstream>
#include <iostream>
#include <map>
#include <memory>
#include <string>
#include <vector>

// Portable unit tests for GPU block-compressed textures:
// 1. paint::GpuFormat geometry & level validation.
// 2. Zero-dependency KTX 2.0 codec round-trip (BC1/BC3/BC7, ASTC 4x4/6x6/8x8, full mip chains) & negative validation.
// 3. ViewImages magic-byte sniffing (.png path returning KTX2 bytes) & mip byte accounting.
// 4. paint::check allowing GpuCompressed for fitted & mask images and rejecting effect/particle/unfitted assets.
// 5. ScenePreparer::page_image zero-copy pass-through & cache reuse.
// 6. weft-cook library: premultiply, BC/ASTC encode+decode accuracy, BC1 opaque-black alpha=255 invariant, RDO mode,
//    skip rules, glob matching, JSON rules, incremental SHA-256 cache, sidecar .png.ktx2 & manifest output.
// 7. External texture C ABI (render_backend.cpp): BC/ASTC format bitmask acceptance, RGB10A2 rejection, and block-aware
//    mip byte budget accounting.
namespace {
    using weft::testing::require;

    void write_le32(std::vector<std::uint8_t>& buf, std::size_t off, std::uint32_t v) {
        buf[off + 0] = static_cast<std::uint8_t>(v & 0xffu);
        buf[off + 1] = static_cast<std::uint8_t>((v >> 8) & 0xffu);
        buf[off + 2] = static_cast<std::uint8_t>((v >> 16) & 0xffu);
        buf[off + 3] = static_cast<std::uint8_t>((v >> 24) & 0xffu);
    }

    std::uint32_t read_le32(const std::vector<std::uint8_t>& buf, std::size_t off) {
        return std::uint32_t(buf[off + 0]) | (std::uint32_t(buf[off + 1]) << 8) |
               (std::uint32_t(buf[off + 2]) << 16) | (std::uint32_t(buf[off + 3]) << 24);
    }

    std::vector<std::uint8_t> make_gradient_rgba(std::uint32_t w, std::uint32_t h, bool translucent) {
        std::vector<std::uint8_t> out(std::size_t(w) * h * 4u);
        for (std::uint32_t y = 0; y < h; ++y) {
            for (std::uint32_t x = 0; x < w; ++x) {
                const std::size_t off = (std::size_t(y) * w + x) * 4u;
                out[off + 0] = static_cast<std::uint8_t>((x * 255u) / std::max(1u, w - 1u));
                out[off + 1] = static_cast<std::uint8_t>((y * 255u) / std::max(1u, h - 1u));
                out[off + 2] = static_cast<std::uint8_t>(((x + y) * 127u) / std::max(1u, w + h - 2u));
                out[off + 3] =
                    translucent ? static_cast<std::uint8_t>((x * 255u) / std::max(1u, w - 1u)) : std::uint8_t(255u);
            }
        }
        return out;
    }

    std::vector<std::uint8_t> make_blocks_rgba(std::uint32_t w, std::uint32_t h) {
        // Distinct 4x4-aligned solid blocks including pure black opaque, pure white, red, green, blue, half-alpha orange.
        std::vector<std::uint8_t> out(std::size_t(w) * h * 4u);
        constexpr std::array<std::array<std::uint8_t, 4>, 6> palette{{
            {0, 0, 0, 255},
            {255, 255, 255, 255},
            {240, 32, 32, 255},
            {32, 220, 48, 255},
            {32, 64, 240, 255},
            {220, 120, 40, 128},
        }};
        for (std::uint32_t y = 0; y < h; ++y) {
            for (std::uint32_t x = 0; x < w; ++x) {
                const std::size_t idx = ((x / 8u) + (y / 8u) * 3u) % palette.size();
                const auto& c = palette[idx];
                const std::size_t off = (std::size_t(y) * w + x) * 4u;
                std::memcpy(out.data() + off, c.data(), 4u);
            }
        }
        return out;
    }

    double compute_rmse(std::span<const std::uint8_t> a, std::span<const std::uint8_t> b, bool check_alpha = true) {
        require(a.size() == b.size() && (a.size() % 4u) == 0u, "equal RGBA buffers");
        double sum_sq = 0.0;
        std::size_t count = 0;
        const std::size_t n = a.size() / 4u;
        for (std::size_t i = 0; i < n; ++i) {
            const std::size_t comps = check_alpha ? 4u : 3u;
            for (std::size_t c = 0; c < comps; ++c) {
                const double d = double(a[i * 4u + c]) - double(b[i * 4u + c]);
                sum_sq += d * d;
                ++count;
            }
        }
        return count ? std::sqrt(sum_sq / double(count)) : 0.0;
    }

    void test_gpu_format_geometry() {
        using weft::paint::GpuFormat;
        using weft::paint::gpu_format_from_vk;
        using weft::paint::gpu_format_info;
        using weft::paint::gpu_format_is_srgb_vk;
        using weft::paint::gpu_format_level_bytes;
        using weft::paint::gpu_format_max_mip_levels;

        require(gpu_format_from_vk(133) == GpuFormat::Bc1Unorm, "BC1 VkFormat");
        require(gpu_format_from_vk(137) == GpuFormat::Bc3Unorm, "BC3 VkFormat");
        require(gpu_format_from_vk(145) == GpuFormat::Bc7Unorm, "BC7 VkFormat");
        require(gpu_format_from_vk(157) == GpuFormat::Astc4x4Unorm, "ASTC 4x4 VkFormat");
        require(gpu_format_from_vk(165) == GpuFormat::Astc6x6Unorm, "ASTC 6x6 VkFormat");
        require(gpu_format_from_vk(171) == GpuFormat::Astc8x8Unorm, "ASTC 8x8 VkFormat");
        require(gpu_format_from_vk(146) == GpuFormat::None && gpu_format_is_srgb_vk(146), "BC7 sRGB detected");
        require(gpu_format_is_srgb_vk(158), "ASTC 4x4 sRGB detected");

        require(gpu_format_level_bytes(GpuFormat::Bc1Unorm, 8, 8) == 32u, "8x8 BC1 = 4*8");
        require(gpu_format_level_bytes(GpuFormat::Bc1Unorm, 1, 1) == 8u, "1x1 BC1 = 1 block");
        require(gpu_format_level_bytes(GpuFormat::Bc7Unorm, 12, 8) == 96u, "12x8 BC7 = 6*16");
        require(gpu_format_level_bytes(GpuFormat::Astc6x6Unorm, 13, 9) == 96u, "13x9 ASTC 6x6 = 3x2*16");
        require(gpu_format_level_bytes(GpuFormat::Astc8x8Unorm, 1, 1) == 16u, "1x1 ASTC 8x8 = 16");
        require(gpu_format_max_mip_levels(64, 32) == 7u, "64x32 has 7 mip levels");
        require(gpu_format_max_mip_levels(1, 1) == 1u, "1x1 has 1 mip level");
        require(gpu_format_info(GpuFormat::Bc7Unorm).is_bc && !gpu_format_info(GpuFormat::Bc7Unorm).is_astc,
                "BC7 flags");
        require(gpu_format_info(GpuFormat::Astc4x4Unorm).is_astc && !gpu_format_info(GpuFormat::Astc4x4Unorm).is_bc,
                "ASTC flags");
    }

    void test_ktx2_codec_roundtrip_and_validation() {
        using weft::paint::GpuFormat;
        using weft::view_codecs::decode_ktx2;
        using weft::view_codecs::encode_ktx2;

        const std::array<GpuFormat, 6> all_formats{GpuFormat::Bc1Unorm,    GpuFormat::Bc3Unorm,
                                                   GpuFormat::Bc7Unorm,    GpuFormat::Astc4x4Unorm,
                                                   GpuFormat::Astc6x6Unorm, GpuFormat::Astc8x8Unorm};

        for (const auto fmt : all_formats) {
            const std::uint32_t w = weft::paint::gpu_format_info(fmt).is_bc ? 12u : 13u;
            const std::uint32_t h = weft::paint::gpu_format_info(fmt).is_bc ? 8u : 9u;
            // Build full mip chain down to 1x1 with distinct deterministic bytes per level.
            std::vector<std::vector<std::uint8_t>> levels;
            std::uint32_t lw = w;
            std::uint32_t lh = h;
            std::uint8_t seed = 0x11u;
            while (true) {
                const auto bytes = weft::paint::gpu_format_level_bytes(fmt, lw, lh);
                std::vector<std::uint8_t> lvl(bytes);
                for (std::size_t i = 0; i < bytes; ++i) {
                    lvl[i] = static_cast<std::uint8_t>((seed + i * 7u) & 0xffu);
                }
                levels.push_back(std::move(lvl));
                if (lw == 1u && lh == 1u) {
                    break;
                }
                lw = std::max(1u, lw / 2u);
                lh = std::max(1u, lh / 2u);
                seed = static_cast<std::uint8_t>(seed + 0x23u);
            }

            std::vector<std::span<const std::uint8_t>> spans;
            for (const auto& l : levels) {
                spans.emplace_back(l);
            }

            const auto ktx2 = encode_ktx2(fmt, w, h, spans, "weft-test");
            weft::paint::Asset asset;
            const auto err = decode_ktx2(ktx2, 4096u, std::size_t(4096u) * 4096u, asset);
            require(!err.has_value(), "KTX2 round-trip decode: " + (err ? *err : std::string{}));
            require(asset.encoding == weft::paint::Encoding::GpuCompressed, "encoding is GpuCompressed");
            require(asset.gpu_format == fmt, "gpu_format matches");
            require(asset.width == w && asset.height == h, "dimensions match");
            require(asset.bytes == levels[0], "level 0 payload exact");
            require(asset.mips.size() + 1u == levels.size(), "mip level count exact");
            for (std::size_t i = 0; i < asset.mips.size(); ++i) {
                require(asset.mips[i] == levels[i + 1u], "mip payload exact");
            }

            // Single-level KTX2 also round-trips.
            const std::array<std::span<const std::uint8_t>, 1> single{levels[0]};
            const auto single_ktx2 = encode_ktx2(fmt, w, h, single);
            weft::paint::Asset single_asset;
            require(!decode_ktx2(single_ktx2, 4096u, std::size_t(4096u) * 4096u, single_asset).has_value(),
                    "single-level KTX2 decodes");
            require(single_asset.mips.empty() && single_asset.bytes == levels[0], "single-level payload exact");
        }

        // Negative validation tests on a valid BC7 8x8 KTX2 baseline.
        const std::vector<std::uint8_t> lvl0(64u, 0x5au);
        const std::array<std::span<const std::uint8_t>, 1> one{lvl0};
        const auto valid = encode_ktx2(GpuFormat::Bc7Unorm, 8u, 8u, one);
        weft::paint::Asset out;

        // 1. Bad magic.
        {
            auto bad = valid;
            bad[0] = 0x00u;
            require(decode_ktx2(bad, 4096u, 1000000u, out).has_value(), "bad magic rejected");
        }
        // 2. Truncated header.
        {
            const auto err = decode_ktx2(std::span(valid).first(40u), 4096u, 1000000u, out);
            require(err.has_value(), "truncated header rejected");
        }
        // 3. Zstd supercompression (scheme == 2) gives clear message.
        {
            auto bad = valid;
            write_le32(bad, 44u, 2u);
            const auto err = decode_ktx2(bad, 4096u, 1000000u, out);
            require(err && err->find("Zstd") != std::string::npos, "Zstd supercompression message");
        }
        // 4. sRGB VkFormat (146 = VK_FORMAT_BC7_SRGB_BLOCK) gives clear UNORM/sRGB message.
        {
            auto bad = valid;
            write_le32(bad, 12u, 146u);
            const auto err = decode_ktx2(bad, 4096u, 1000000u, out);
            require(err && err->find("sRGB") != std::string::npos, "sRGB VkFormat rejected with guidance");
        }
        // 5. Unsupported VkFormat (37 = VK_FORMAT_R8G8B8A8_UNORM).
        {
            auto bad = valid;
            write_le32(bad, 12u, 37u);
            require(decode_ktx2(bad, 4096u, 1000000u, out).has_value(), "uncompressed VkFormat rejected");
        }
        // 6. Non-2D: pixelDepth != 0, layerCount != 0, faceCount != 1.
        {
            auto bad = valid;
            write_le32(bad, 28u, 2u);
            require(decode_ktx2(bad, 4096u, 1000000u, out).has_value(), "3D KTX2 rejected");
        }
        {
            auto bad = valid;
            write_le32(bad, 32u, 2u);
            require(decode_ktx2(bad, 4096u, 1000000u, out).has_value(), "array KTX2 rejected");
        }
        {
            auto bad = valid;
            write_le32(bad, 36u, 6u);
            require(decode_ktx2(bad, 4096u, 1000000u, out).has_value(), "cubemap KTX2 rejected");
        }
        // 7. Missing KHR_DF_FLAG_ALPHA_PREMULTIPLIED in DFD.
        {
            auto bad = valid;
            const std::uint32_t dfd_off = read_le32(bad, 48u);
            // Basic DFD block starts at dfd_off + 4; word 2 is at +12; byte 3 of word 2 is flags.
            bad[dfd_off + 4u + 11u] = 0u;
            const auto err = decode_ktx2(bad, 4096u, 1000000u, out);
            require(err && err->find("premultiplied") != std::string::npos, "non-premultiplied DFD rejected");
        }
        // 8. Non-"rd" KTXorientation in KVD (mutate "rd" -> "ru").
        {
            auto bad = valid;
            const std::uint32_t kvd_off = read_le32(bad, 56u);
            const std::uint32_t kvd_len = read_le32(bad, 60u);
            bool mutated = false;
            for (std::size_t i = kvd_off; i + 2u < kvd_off + kvd_len; ++i) {
                if (bad[i] == 'r' && bad[i + 1u] == 'd' && bad[i + 2u] == '\0') {
                    bad[i + 1u] = 'u';
                    mutated = true;
                    break;
                }
            }
            require(mutated, "located KTXorientation rd");
            const auto err = decode_ktx2(bad, 4096u, 1000000u, out);
            require(err && err->find("orientation") != std::string::npos, "non-rd KTXorientation rejected");
        }
        // 9. Dimension bounds enforced.
        {
            const auto err = decode_ktx2(valid, 4u, 1000000u, out);
            require(err && err->find("bounds") != std::string::npos, "side bound enforced");
        }
    }

    void test_view_images_sniffing_and_budget() {
        const auto png = weft::testing::encode_png(32, 32, make_gradient_rgba(32, 32, false));
        weft::cook::CookImageOptions opts;
        opts.format = weft::paint::GpuFormat::Bc7Unorm;
        opts.quality = weft::cook::QualityPreset::Fast;
        opts.generate_mips = true;
        opts.min_side = 16;
        const auto cooked = weft::cook::cook_image_bytes(png, opts);
        require(cooked.status == weft::cook::CookStatus::Cooked, "cook 32x32 BC7");
        require(cooked.mip_levels == 6u, "32x32 has 6 mip levels");

        // Serve KTX2 bytes under a .png path (Shipping sidecar pattern: zero URL changes).
        const std::map<std::string, std::vector<std::uint8_t>> files{{"ui/hero.png", cooked.ktx2_bytes}};
        weft::ViewResourceReader reader = [&](std::string_view path) -> std::optional<std::vector<std::uint8_t>> {
            const auto it = files.find(std::string(path));
            return it == files.end() ? std::nullopt : std::optional(it->second);
        };
        std::vector<std::string> diags;
        weft::ViewImages images("ui/page.css", reader, [&](std::string m) {
            diags.push_back(std::move(m));
        });
        const auto asset = images.image("hero.png");
        require(asset && diags.empty(), "KTX2 served under .png path decoded cleanly");
        require(asset->encoding == weft::paint::Encoding::GpuCompressed, "decoded as GpuCompressed");
        require(asset->gpu_format == weft::paint::GpuFormat::Bc7Unorm, "format BC7");
        require(asset->width == 32u && asset->height == 32u, "32x32");
        require(asset->mips.size() == 5u, "5 smaller mip levels");

        std::size_t expected_bytes = asset->bytes.size();
        for (const auto& m : asset->mips) {
            expected_bytes += m.size();
        }
        // 32x32 BC7: 1024 + 256 + 64 + 16 + 16 + 16 = 1392 bytes.
        require(expected_bytes == 1392u && images.bytes() == expected_bytes,
                "ViewImages byte budget includes level 0 + all mip levels");
    }

    void test_paint_check_and_scene_preparer() {
        using namespace weft;
        auto gpu_asset = std::make_shared<paint::Asset>();
        gpu_asset->width = 8u;
        gpu_asset->height = 8u;
        gpu_asset->encoding = paint::Encoding::GpuCompressed;
        gpu_asset->gpu_format = paint::GpuFormat::Bc7Unorm;
        gpu_asset->bytes.assign(64u, 0x22u);
        gpu_asset->mips = {std::vector<std::uint8_t>(16u, 0x33u), std::vector<std::uint8_t>(16u, 0x44u),
                           std::vector<std::uint8_t>(16u, 0x55u)};

        // 1. Fitted image with GpuCompressed is accepted by paint::check.
        {
            paint::DisplayList list;
            list.assets.push_back(gpu_asset);
            paint::Image img;
            img.asset = 0;
            img.fitted = true;
            img.fit.area = {0, 0, 8, 8};
            img.uv = {0, 0, 1, 1};
            list.images.push_back(img);
            paint::Item item;
            item.kind = paint::Item::Kind::Image;
            item.width = 8;
            item.height = 8;
            item.clip = {0, 0, 8, 8};
            item.payload = 0;
            list.items.push_back(item);
            require(paint::check(list, 8).has_value(), "fitted GpuCompressed image passes paint::check");
        }

        // 2. Unfitted image with GpuCompressed is rejected.
        {
            paint::DisplayList list;
            list.assets.push_back(gpu_asset);
            paint::Image img;
            img.asset = 0;
            img.fitted = false;
            list.images.push_back(img);
            paint::Item item;
            item.kind = paint::Item::Kind::Image;
            item.width = 8;
            item.height = 8;
            item.clip = {0, 0, 8, 8};
            item.payload = 0;
            list.items.push_back(item);
            require(!paint::check(list, 8).has_value(), "unfitted GpuCompressed image rejected");
        }

        // 3. Mask image with GpuCompressed is accepted.
        {
            paint::DisplayList list;
            list.assets.push_back(gpu_asset);
            auto mask_data =
                std::make_shared<std::vector<std::array<float, 2>>>(clip_mask_layer_floats / 2u, std::array<float, 2>{});
            const auto entries = clip_mask_entries(mask_data, 1u, identity_clip_map, 1u);
            list.clips.insert(list.clips.end(), entries.begin(), entries.end());
            paint::Item item;
            item.kind = paint::Item::Kind::Box;
            item.width = 8;
            item.height = 8;
            item.clip = {0, 0, 8, 8};
            item.clips_begin = 0;
            item.clips_count = static_cast<std::uint32_t>(entries.size());
            item.payload = 0;
            list.boxes.push_back(paint::Box{});
            list.items.push_back(item);
            require(paint::check(list, 8).has_value(), "mask GpuCompressed image passes paint::check");
        }

        // 4. Corrupted mip byte size is rejected.
        {
            auto broken = std::make_shared<paint::Asset>(*gpu_asset);
            broken->mips[0].resize(8u);
            paint::DisplayList list;
            list.assets.push_back(broken);
            paint::Image img;
            img.asset = 0;
            img.fitted = true;
            img.fit.area = {0, 0, 8, 8};
            list.images.push_back(img);
            paint::Item item;
            item.kind = paint::Item::Kind::Image;
            item.width = 8;
            item.height = 8;
            item.clip = {0, 0, 8, 8};
            item.payload = 0;
            list.items.push_back(item);
            require(!paint::check(list, 8).has_value(), "bad mip size rejected by paint::check");
        }

        // 5. ScenePreparer::page_image zero-copy pass-through and cache reuse.
        {
            SceneText text(FontCatalog{});
            SceneNativeWork work;
            ScenePreparer preparer(text, work, 2048u);

            SceneFrame frame;
            frame.root.identity = {1, 1, 1};
            frame.root.tag = "div";
            frame.root.box = {0, 0, 64, 64};
            frame.root.style["background-color"] = "#101010";

            SceneNode box;
            box.identity = {1, 1, 2};
            box.tag = "div";
            box.box = {8, 8, 32, 32};
            box.style["background-image"] = "url(hero.png)";
            box.style["background-size"] = "100% 100%";
            box.background_image = gpu_asset;
            frame.root.children.push_back(box);

            const auto p1 = preparer.prepare(frame, 1.0f, 64, 64, std::nullopt, 0, {});
            require(p1 != nullptr, "ScenePreparer prepares compressed page image");
            require(work.page_image_builds == 1u && work.page_image_reuses == 0u, "built once");

            std::shared_ptr<const SceneImage> found;
            for (const auto& img : p1->images) {
                if (img && img->format == SceneImage::Format::Bc7) {
                    found = img;
                    break;
                }
            }
            require(found != nullptr, "SceneImage has Format::Bc7");
            require(!found->atlas.has_value(), "compressed image is never atlased");
            require(found->pixels == gpu_asset->bytes && found->mips == gpu_asset->mips,
                    "compressed pixels and mips passed through verbatim");

            const auto p2 = preparer.prepare(frame, 1.0f, 64, 64, std::nullopt, 0, {});
            require(p2 != nullptr && work.page_image_reuses == 1u, "cached compressed page image reused");
        }
    }

    void test_cook_all_formats_quality_and_bc1_black_invariant() {
        using namespace weft::cook;
        using weft::paint::GpuFormat;

        const auto blocks_rgba = make_blocks_rgba(48, 48);
        const auto blocks_premul = premultiply_srgb_rgba(blocks_rgba);
        const auto blocks_png = weft::testing::encode_png(48, 48, blocks_rgba);

        const auto opaque_grad = make_gradient_rgba(48, 48, false);
        const auto opaque_png = weft::testing::encode_png(48, 48, opaque_grad);

        struct Case {
            GpuFormat fmt;
            bool translucent;
            double max_rmse;
            float rdo;
        };

        const std::array<Case, 8> cases{{
            {GpuFormat::Bc7Unorm, true, 4.0, 0.0f},
            {GpuFormat::Bc7Unorm, true, 7.0, 1.5f},
            {GpuFormat::Bc3Unorm, true, 8.0, 0.0f},
            {GpuFormat::Bc1Unorm, false, 9.0, 0.0f},
            {GpuFormat::Bc1Unorm, false, 12.0, 1.5f},
            {GpuFormat::Astc4x4Unorm, true, 5.0, 0.0f},
            {GpuFormat::Astc6x6Unorm, true, 10.0, 0.0f},
            {GpuFormat::Astc8x8Unorm, true, 14.0, 0.0f},
        }};

        for (const auto& tc : cases) {
            CookImageOptions opts;
            opts.format = tc.fmt;
            opts.quality = QualityPreset::Balanced;
            opts.rdo_lambda = tc.rdo;
            opts.generate_mips = true;
            opts.min_side = 16;

            const auto& src_png = tc.translucent ? blocks_png : opaque_png;
            const auto& ref_rgba = tc.translucent ? blocks_premul : opaque_grad;
            const auto res = cook_image_bytes(src_png, opts);
            require(res.status == CookStatus::Cooked,
                    std::string("cook succeeded for ") + weft::paint::gpu_format_info(tc.fmt).name + ": " + res.reason);
            require(res.width == 48u && res.height == 48u && res.mip_levels == 6u, "48x48 cooked with 6 mip levels");

            const auto asset = weft::view_decode_image(res.ktx2_bytes);
            require(asset && asset->encoding == weft::paint::Encoding::GpuCompressed && asset->gpu_format == tc.fmt,
                    "view_decode_image decodes cooked KTX2");

            // Decompress level 0 and check accuracy against premultiplied reference.
            const auto dec0 = decode_gpu_level(tc.fmt, 48u, 48u, asset->bytes);
            require(dec0.has_value(), "decode_gpu_level succeeded");
            const double rmse = compute_rmse(*dec0, ref_rgba, tc.translucent);
            require(rmse <= tc.max_rmse,
                    std::string(weft::paint::gpu_format_info(tc.fmt).name) + " RMSE too high: " + std::to_string(rmse));

            // Decompress mip 1 (24x24) and smallest mip (1x1) too.
            const auto ref_mips = weft::scene_image_mips(ref_rgba, 48u, 48u);
            require(asset->mips.size() == ref_mips.size(), "mip chain matches scene_image_mips length");
            const auto dec1 = decode_gpu_level(tc.fmt, 24u, 24u, asset->mips[0]);
            require(dec1.has_value(), "decode mip 1 succeeded");
            require(compute_rmse(*dec1, ref_mips[0], tc.translucent) <= tc.max_rmse + 3.0, "mip 1 accuracy");
            const auto dec_last = decode_gpu_level(tc.fmt, 1u, 1u, asset->mips.back());
            require(dec_last.has_value(), "decode 1x1 mip succeeded");
        }

        // CRITICAL BC1 invariant: pure black opaque block MUST decode with alpha == 255 (never 3-color transparent!).
        std::vector<std::uint8_t> black_and_red(32u * 32u * 4u, 0u);
        for (std::uint32_t y = 0; y < 32u; ++y) {
            for (std::uint32_t x = 0; x < 32u; ++x) {
                const std::size_t off = (std::size_t(y) * 32u + x) * 4u;
                black_and_red[off + 0] = (x < 16u) ? 0u : 220u;
                black_and_red[off + 1] = 0u;
                black_and_red[off + 2] = (y < 16u) ? 0u : 180u;
                black_and_red[off + 3] = 255u;
            }
        }
        const auto br_png = weft::testing::encode_png(32, 32, black_and_red);
        for (const float rdo : {0.0f, 1.5f}) {
            CookImageOptions opts;
            opts.format = GpuFormat::Bc1Unorm;
            opts.quality = QualityPreset::High;
            opts.rdo_lambda = rdo;
            opts.generate_mips = true;
            const auto res = cook_image_bytes(br_png, opts);
            require(res.status == CookStatus::Cooked, "BC1 black/red cook succeeded");
            const auto asset = weft::view_decode_image(res.ktx2_bytes);
            require(asset.has_value(), "BC1 black/red decoded");
            const auto dec = decode_gpu_level(GpuFormat::Bc1Unorm, 32u, 32u, asset->bytes);
            require(dec.has_value(), "BC1 unpacked");
            for (std::size_t i = 0; i < 32u * 32u; ++i) {
                require((*dec)[i * 4u + 3u] == 255u,
                        "BC1_RGBA_UNORM opaque black pixel stayed alpha=255 (no 3-color punchthrough)");
            }
        }
    }

    void test_cook_skip_rules_globs_json_and_cache() {
        using namespace weft::cook;
        using weft::paint::GpuFormat;

        // Glob matching checks.
        require(glob_match("*.png", "hero.png"), "single-segment *");
        require(!glob_match("*.png", "sub/hero.png"), "* does not cross /");
        require(glob_match("**/*.png", "hero.png"), "**/ matches zero directories");
        require(glob_match("**/*.png", "a/b/hero.png"), "**/ matches nested directories");
        require(glob_match("icons/**", "icons/small/ok.png"), "prefix/** matches nested");
        require(glob_match("img_?.png", "img_1.png") && !glob_match("img_?.png", "img_12.png"), "? single char");

        // Skip rules: min_side, BC non-4x4 vs ASTC non-4x4, already-KTX2.
        const auto tiny_png = weft::testing::encode_png(16, 16, make_gradient_rgba(16, 16, false));
        {
            CookImageOptions opts;
            opts.format = GpuFormat::Bc7Unorm;
            opts.min_side = 32;
            const auto res = cook_image_bytes(tiny_png, opts);
            require(res.status == CookStatus::Skipped && res.reason.find("min-side") != std::string::npos,
                    "16x16 skipped by min_side=32");
        }
        const auto odd_png = weft::testing::encode_png(34, 36, make_gradient_rgba(34, 36, false));
        {
            CookImageOptions opts;
            opts.format = GpuFormat::Bc7Unorm;
            opts.min_side = 16;
            const auto bc_res = cook_image_bytes(odd_png, opts);
            require(bc_res.status == CookStatus::Skipped && bc_res.reason.find("multiples of 4") != std::string::npos,
                    "34x36 skipped for BC7");

            opts.format = GpuFormat::Astc4x4Unorm;
            opts.quality = QualityPreset::Fast;
            const auto astc_res = cook_image_bytes(odd_png, opts);
            require(astc_res.status == CookStatus::Cooked, "34x36 cooked for ASTC 4x4");

            // Cooking an already-KTX2 buffer skips cleanly.
            const auto ktx_again = cook_image_bytes(astc_res.ktx2_bytes, opts);
            require(ktx_again.status == CookStatus::Skipped, "already-KTX2 input skipped");
        }

        // JSON rules + directory batch cook + sidecars + incremental cache + manifest.
        const std::string rules_text = R"JSON({
            "format": "bc7",
            "quality": "fast",
            "minSide": 32,
            "mips": true,
            "exclude": ["**/excluded/**"],
            "overrides": [
                { "pattern": "bg/**", "format": "bc1", "mips": false },
                { "pattern": "mobile/**", "format": "astc6x6" },
                { "pattern": "ui/keep_raw.png", "skip": true }
            ]
        })JSON";
        const auto rules = parse_rules_json(rules_text);
        require(rules.has_value(), "valid rules JSON parses");

        const auto tmp_root = std::filesystem::temp_directory_path() / "weft_gpu_texture_tests_cook";
        std::error_code ec;
        std::filesystem::remove_all(tmp_root, ec);

        const auto in_dir = tmp_root / "in";
        const auto out_dir = tmp_root / "out";
        const auto cache_dir = tmp_root / "cache";
        const auto manifest_path = tmp_root / "manifest.json";

        auto write_bin = [](const std::filesystem::path& p, const std::vector<std::uint8_t>& bytes) {
            std::filesystem::create_directories(p.parent_path());
            std::ofstream f(p, std::ios::binary | std::ios::trunc);
            f.write(reinterpret_cast<const char*>(bytes.data()), static_cast<std::streamsize>(bytes.size()));
            require(bool(f), "wrote test fixture " + p.string());
        };

        const auto big_png = weft::testing::encode_png(32, 32, make_gradient_rgba(32, 32, false));
        write_bin(in_dir / "ui" / "hero.png", big_png);
        write_bin(in_dir / "ui" / "keep_raw.png", big_png);
        write_bin(in_dir / "ui" / "tiny.png", tiny_png);
        write_bin(in_dir / "bg" / "sky.png", big_png);
        write_bin(in_dir / "mobile" / "card.png", odd_png);
        write_bin(in_dir / "ui" / "excluded" / "skip.png", big_png);

        CookJob job;
        job.input = in_dir;
        job.output = out_dir;
        job.rules = *rules;
        job.cache_dir = cache_dir;
        job.manifest_path = manifest_path;
        job.copy_uncompressed = true;

        // First pass: cache miss.
        const auto r1 = cook_path(job);
        require(r1.has_value(), "first batch cook succeeded");
        require(r1->failed == 0u && r1->cooked == 3u && r1->cached == 0u && r1->skipped == 3u,
                "first batch counts: 3 cooked (0 cached), 3 skipped");
        require(std::filesystem::exists(out_dir / "ui" / "hero.png.ktx2"), "hero.png.ktx2 sidecar written");
        require(std::filesystem::exists(out_dir / "bg" / "sky.png.ktx2"), "sky.png.ktx2 sidecar written");
        require(std::filesystem::exists(out_dir / "mobile" / "card.png.ktx2"), "card.png.ktx2 sidecar written");
        require(std::filesystem::exists(out_dir / "ui" / "keep_raw.png"), "skipped file copied with --copy-uncompressed");
        require(std::filesystem::exists(out_dir / "ui" / "tiny.png"), "tiny file copied with --copy-uncompressed");
        require(std::filesystem::exists(manifest_path), "manifest written");

        // Verify per-file overrides actually took effect in the written KTX2 files!
        auto read_file = [](const std::filesystem::path& p) {
            std::ifstream f(p, std::ios::binary | std::ios::ate);
            const auto sz = f.tellg();
            std::vector<std::uint8_t> b(static_cast<std::size_t>(sz));
            f.seekg(0);
            f.read(reinterpret_cast<char*>(b.data()), sz);
            return b;
        };
        const auto sky_asset = weft::view_decode_image(read_file(out_dir / "bg" / "sky.png.ktx2"));
        require(sky_asset && sky_asset->gpu_format == GpuFormat::Bc1Unorm && sky_asset->mips.empty(),
                "bg/** override applied: BC1 with mips=false");
        const auto card_asset = weft::view_decode_image(read_file(out_dir / "mobile" / "card.png.ktx2"));
        require(card_asset && card_asset->gpu_format == GpuFormat::Astc6x6Unorm && !card_asset->mips.empty(),
                "mobile/** override applied: ASTC 6x6 with mips=true");

        // Second pass: clean output dir, reuse cache -> 100% cache hits!
        std::filesystem::remove_all(out_dir, ec);
        const auto r2 = cook_path(job);
        require(r2.has_value(), "second batch cook succeeded");
        require(r2->failed == 0u && r2->cooked == 3u && r2->cached == 3u && r2->skipped == 3u,
                "second batch counts: all 3 cooked files served from incremental cache");

        std::filesystem::remove_all(tmp_root, ec);
    }

    // Minimal fake render backend to verify external texture C ABI compressed format support & byte budgets.
    struct FakeRender {
        static weft_render_result prepare(void*, const weft_render_frame*, uint64_t*) noexcept {
            return WEFT_RENDER_UNSUPPORTED_FEATURE;
        }
        static void release_prepared(void*, uint64_t) noexcept {
        }
        static weft_render_result encode(void*, uint64_t, const weft_render_pass*, uint64_t*) noexcept {
            return WEFT_RENDER_UNSUPPORTED_FEATURE;
        }
        static void discard_encoded(void*, uint64_t) noexcept {
        }
        static void submitted(void*, uint64_t, uint64_t) noexcept {
        }
        static void completed(void*, uint64_t) noexcept {
        }
        static void abandon(void*) noexcept {
        }
        static weft_render_result shutdown(void*) noexcept {
            return WEFT_RENDER_OK;
        }

        static weft_render_result import_tex(void*, const weft_render_external_texture*, uint64_t* out_id) noexcept {
            static uint64_t next = 100;
            *out_id = next++;
            return WEFT_RENDER_OK;
        }
        static void release_tex(void*, uint64_t) noexcept {
        }
        static weft_render_result prepare_ext(void*, const weft_render_frame*, const weft_render_external_asset*,
                                              uint32_t, uint64_t*) noexcept {
            return WEFT_RENDER_UNSUPPORTED_FEATURE;
        }
    };

    void test_external_texture_compressed_c_abi() {
        weft_render_backend table{};
        table.struct_size = sizeof(table);
        table.abi_version = WEFT_RENDER_ABI_VERSION;
        table.api = WEFT_RENDER_API_CUSTOM_BEGIN;
        table.device_epoch = 1;
        table.queue = 1;
        table.capabilities.struct_size = sizeof(table.capabilities);
        table.capabilities.features = WEFT_RENDER_FEATURE_SOLID | WEFT_RENDER_FEATURE_IMAGE;
        table.capabilities.target_formats = 1u << WEFT_RENDER_TARGET_LINEAR_RGBA8;
        table.capabilities.max_texture_size = 1024;
        table.capabilities.max_target_size = 1024;
        table.prepare = &FakeRender::prepare;
        table.release_prepared = &FakeRender::release_prepared;
        table.encode = &FakeRender::encode;
        table.discard_encoded = &FakeRender::discard_encoded;
        table.submitted = &FakeRender::submitted;
        table.completed = &FakeRender::completed;
        table.abandon = &FakeRender::abandon;
        table.shutdown = &FakeRender::shutdown;

        weft_renderer* renderer{};
        require(weft_renderer_create(&table, nullptr, &renderer) == WEFT_RENDER_OK, "create fake renderer");

        weft_render_external_backend ext{};
        ext.struct_size = sizeof(ext);
        ext.abi_version = WEFT_RENDER_EXTERNAL_ABI_VERSION;
        ext.max_textures = 8;
        ext.max_texture_bytes = 256; // Tight budget to verify block-aware mip byte accounting!
        ext.formats = (1u << WEFT_RENDER_TARGET_LINEAR_RGBA8) | (1u << WEFT_RENDER_TARGET_LINEAR_BC1) |
                      (1u << WEFT_RENDER_TARGET_SRGB_BC1) | (1u << WEFT_RENDER_TARGET_LINEAR_BC3) |
                      (1u << WEFT_RENDER_TARGET_SRGB_BC3) | (1u << WEFT_RENDER_TARGET_LINEAR_BC7) |
                      (1u << WEFT_RENDER_TARGET_SRGB_BC7) | (1u << WEFT_RENDER_TARGET_LINEAR_ASTC_4X4) |
                      (1u << WEFT_RENDER_TARGET_SRGB_ASTC_4X4) | (1u << WEFT_RENDER_TARGET_LINEAR_ASTC_6X6) |
                      (1u << WEFT_RENDER_TARGET_SRGB_ASTC_6X6) | (1u << WEFT_RENDER_TARGET_LINEAR_ASTC_8X8) |
                      (1u << WEFT_RENDER_TARGET_SRGB_ASTC_8X8);
        ext.import_texture = &FakeRender::import_tex;
        ext.release_texture = &FakeRender::release_tex;
        ext.prepare = &FakeRender::prepare_ext;

        // Bit 6 (RGB10A2) must remain disallowed for external textures.
        auto bad_ext = ext;
        bad_ext.formats |= (1u << WEFT_RENDER_TARGET_LINEAR_RGB10A2);
        require(weft_renderer_install_external_backend(renderer, &bad_ext) == WEFT_RENDER_INVALID_ARGUMENT,
                "RGB10A2 remains disallowed for external textures");

        require(weft_renderer_install_external_backend(renderer, &ext) == WEFT_RENDER_OK,
                "install external backend advertising BC1/BC3/BC7 + ASTC 4x4/6x6/8x8");

        weft_render_info info{};
        info.struct_size = sizeof(info);
        require(weft_renderer_get_info(renderer, &info) == WEFT_RENDER_OK, "get_info");

        static constexpr std::uint64_t dummy_native = 1;
        auto make_desc = [&](std::uint64_t id, std::uint32_t w, std::uint32_t h, std::uint32_t mips,
                             std::uint32_t fmt) {
            weft_render_external_texture d{};
            d.struct_size = sizeof(d);
            d.abi_version = WEFT_RENDER_EXTERNAL_ABI_VERSION;
            d.identity = info.identity;
            d.content_id = id;
            d.content_version = 1;
            d.width = w;
            d.height = h;
            d.format = fmt;
            d.encoding = WEFT_RENDER_EXTERNAL_LINEAR_PREMULTIPLIED;
            d.origin = WEFT_RENDER_EXTERNAL_TOP_LEFT;
            d.synchronization = WEFT_RENDER_EXTERNAL_SAME_QUEUE_ORDERED;
            d.mip_levels = mips;
            d.native_texture = &dummy_native;
            d.native_texture_size = sizeof(dummy_native);
            return d;
        };

        // 8x8 BC7 with 4 mips: 64 + 16 + 16 + 16 = 112 bytes.
        weft_render_handle h_bc7{};
        const auto d_bc7 = make_desc(1, 8, 8, 4, WEFT_RENDER_TARGET_SRGB_BC7);
        require(weft_renderer_import_texture(renderer, &d_bc7, &h_bc7) == WEFT_RENDER_OK, "import sRGB BC7");

        weft_render_external_info ext_info{};
        ext_info.struct_size = sizeof(ext_info);
        require(weft_renderer_get_external_info(renderer, &ext_info) == WEFT_RENDER_OK, "get_external_info");
        require(ext_info.texture_bytes == 112u, "8x8 BC7 4 mips == 112 bytes");

        // 8x8 BC1 with 4 mips: 32 + 8 + 8 + 8 = 56 bytes (total 168).
        weft_render_handle h_bc1{};
        const auto d_bc1 = make_desc(2, 8, 8, 4, WEFT_RENDER_TARGET_LINEAR_BC1);
        require(weft_renderer_import_texture(renderer, &d_bc1, &h_bc1) == WEFT_RENDER_OK, "import Linear BC1");
        require(weft_renderer_get_external_info(renderer, &ext_info) == WEFT_RENDER_OK &&
                    ext_info.texture_bytes == 168u,
                "BC7 + BC1 == 168 bytes");

        // 12x12 ASTC 6x6 with 1 mip: 2x2 * 16 = 64 bytes (total 232 <= 256).
        weft_render_handle h_astc{};
        const auto d_astc = make_desc(3, 12, 12, 1, WEFT_RENDER_TARGET_SRGB_ASTC_6X6);
        require(weft_renderer_import_texture(renderer, &d_astc, &h_astc) == WEFT_RENDER_OK, "import sRGB ASTC 6x6");
        require(weft_renderer_get_external_info(renderer, &ext_info) == WEFT_RENDER_OK &&
                    ext_info.texture_bytes == 232u,
                "BC7 + BC1 + ASTC6x6 == 232 bytes");

        // Another 8x8 BC1 (32 bytes -> 264 > 256) hits budget -> BUSY!
        weft_render_handle h_over{};
        const auto d_over = make_desc(4, 8, 8, 1, WEFT_RENDER_TARGET_LINEAR_BC1);
        require(weft_renderer_import_texture(renderer, &d_over, &h_over) == WEFT_RENDER_BUSY,
                "compressed byte budget enforced");

        require(weft_renderer_release_texture(renderer, h_bc7) == WEFT_RENDER_OK, "release BC7");
        require(weft_renderer_release_texture(renderer, h_bc1) == WEFT_RENDER_OK, "release BC1");
        require(weft_renderer_release_texture(renderer, h_astc) == WEFT_RENDER_OK, "release ASTC");
        require(weft_renderer_destroy(renderer) == WEFT_RENDER_OK, "destroy renderer");
    }
} // namespace

int main() {
    try {
        test_gpu_format_geometry();
        test_ktx2_codec_roundtrip_and_validation();
        test_view_images_sniffing_and_budget();
        test_paint_check_and_scene_preparer();
        test_cook_all_formats_quality_and_bc1_black_invariant();
        test_cook_skip_rules_globs_json_and_cache();
        test_external_texture_compressed_c_abi();
        std::cout << "PASS gpu texture contract\n";
        return 0;
    } catch (const std::exception& e) {
        std::cerr << "FAIL: " << e.what() << '\n';
        return 1;
    }
}
