#define NOMINMAX
#define _CRT_SECURE_NO_WARNINGS
#include <weft/render_backend.h>
#include <weft/render_backend_d3d11.h>
#include <weft/render_backend_d3d12.h>
#include <weft/render_external_texture.h>
#include <weft/weft.h>

#include "cook.hpp"
#include "paint/gpu_format.hpp"
#include "support/check.hpp"
#include "support/png_bytes.hpp"
#include "view/view_image_ktx2.hpp"

#include <d3d11.h>
#include <d3d12.h>
#include <d3d12sdklayers.h>
#include <dxgi1_4.h>
#include <wrl/client.h>

#ifdef WEFT_TEST_VULKAN
#include <weft/render_backend_vulkan.h>

#include "render/backends/vulkan/device.hpp"
#include "render/backends/vulkan/pipeline.hpp"
#endif

#include <algorithm>
#include <array>
#include <cmath>
#include <cstddef>
#include <cstdint>
#include <cstring>
#include <iostream>
#include <map>
#include <memory>
#include <stdexcept>
#include <string>
#include <string_view>
#include <vector>

// End-to-end GPU rendering tests for block-compressed textures across D3D11 (WARP), D3D12 (WARP + debug layer), and
// Vulkan (machine device + validation layer):
// 1. Page KTX2 images (BC7, BC3, BC1 with full mipmap chains, served under .png URLs via magic-byte sniffing) drawn in
//    <img>, background-image, border-image, mask-image, and scaled-down mipmap sampling against the PNG reference.
// 2. Unsupported compressed format (ASTC 4x4 on D3D11/D3D12) cleanly returns WEFT_RENDER_UNSUPPORTED_FEATURE with a
//    descriptive failure message and zero debug layer errors.
// 3. External compressed host textures (-weft-texture) imported as BC7_UNORM and BC7_UNORM_SRGB (with multi-level
//    mipmaps) across D3D11, D3D12, and Vulkan.
namespace {
    using Microsoft::WRL::ComPtr;
    using weft::testing::require;
    using Pixels = std::vector<std::uint8_t>;

    constexpr unsigned width = 320;
    constexpr unsigned height = 200;
    // Clear/game backdrop color in BGRA.
    constexpr std::array<std::uint8_t, 4> backdrop{0x70, 0x50, 0x20, 0xff};
    constexpr std::uint64_t queue_id = 1;

    void ok(weft_render_result result, const char* what) {
        if (result != WEFT_RENDER_OK) {
            throw std::runtime_error(std::string(what) + " result=" + std::to_string(result));
        }
    }

    void ok(weft_result result, const char* what) {
        if (result != WEFT_OK) {
            throw std::runtime_error(std::string(what) + ": " + weft_result_string(result));
        }
    }

    std::string last_failure_of(weft_renderer* renderer) {
        std::string text;
        weft_renderer_last_failure(
            renderer,
            [](void* user, const char* utf8, std::size_t bytes) noexcept {
                static_cast<std::string*>(user)->assign(utf8, bytes);
            },
            &text);
        return text;
    }

    std::array<std::uint8_t, 4> pixel_bgra(const Pixels& p, unsigned x, unsigned y) {
        const auto* at = p.data() + (std::size_t(y) * width + x) * 4u;
        return {at[0], at[1], at[2], at[3]};
    }

    bool close_rgba(const std::array<std::uint8_t, 4>& a, const std::array<std::uint8_t, 4>& b, int tol) {
        for (unsigned c = 0; c < 4u; ++c) {
            if (std::abs(int(a[c]) - int(b[c])) > tol) {
                return false;
            }
        }
        return true;
    }

    double region_rmse(const Pixels& a, const Pixels& b, unsigned rx, unsigned ry, unsigned rw, unsigned rh) {
        double sum_sq = 0.0;
        std::size_t count = 0;
        for (unsigned y = ry; y < ry + rh; ++y) {
            for (unsigned x = rx; x < rx + rw; ++x) {
                const auto pa = pixel_bgra(a, x, y);
                const auto pb = pixel_bgra(b, x, y);
                for (unsigned c = 0; c < 4u; ++c) {
                    const double d = double(pa[c]) - double(pb[c]);
                    sum_sq += d * d;
                    ++count;
                }
            }
        }
        return count ? std::sqrt(sum_sq / double(count)) : 0.0;
    }

    // Synthetic test images (straight sRGB RGBA8).
    std::vector<std::uint8_t> make_hero_rgba() {
        // 64x64 colorful translucent UI emblem: left half opaque warm gold->coral gradient, right half 50% alpha cyan.
        std::vector<std::uint8_t> out(64u * 64u * 4u);
        for (unsigned y = 0; y < 64u; ++y) {
            for (unsigned x = 0; x < 64u; ++x) {
                const std::size_t off = (std::size_t(y) * 64u + x) * 4u;
                if (x < 32u) {
                    out[off + 0] = 240u;
                    out[off + 1] = static_cast<std::uint8_t>(80u + (y * 140u) / 63u);
                    out[off + 2] = 40u;
                    out[off + 3] = 255u;
                } else {
                    out[off + 0] = 40u;
                    out[off + 1] = 220u;
                    out[off + 2] = 240u;
                    out[off + 3] = 128u;
                }
            }
        }
        return out;
    }

    std::vector<std::uint8_t> make_bc1_opaque_rgba() {
        // 64x64 opaque image with a pure-black upper half and bright green lower half (proves BC1 stays opaque).
        std::vector<std::uint8_t> out(64u * 64u * 4u);
        for (unsigned y = 0; y < 64u; ++y) {
            for (unsigned x = 0; x < 64u; ++x) {
                const std::size_t off = (std::size_t(y) * 64u + x) * 4u;
                if (y < 32u) {
                    out[off + 0] = 0u;
                    out[off + 1] = 0u;
                    out[off + 2] = 0u;
                    out[off + 3] = 255u;
                } else {
                    out[off + 0] = 40u;
                    out[off + 1] = 210u;
                    out[off + 2] = 60u;
                    out[off + 3] = 255u;
                }
            }
        }
        return out;
    }

    std::vector<std::uint8_t> make_mask_rgba() {
        // 64x64 mask: inner 32x32 square opaque white, outer ring fully transparent.
        std::vector<std::uint8_t> out(64u * 64u * 4u, 0u);
        for (unsigned y = 16u; y < 48u; ++y) {
            for (unsigned x = 16u; x < 48u; ++x) {
                const std::size_t off = (std::size_t(y) * 64u + x) * 4u;
                out[off + 0] = 255u;
                out[off + 1] = 255u;
                out[off + 2] = 255u;
                out[off + 3] = 255u;
            }
        }
        return out;
    }

    std::vector<std::uint8_t> make_border_rgba() {
        // 48x48 9-slice border: solid magenta 16px frame, transparent center.
        std::vector<std::uint8_t> out(48u * 48u * 4u, 0u);
        for (unsigned y = 0; y < 48u; ++y) {
            for (unsigned x = 0; x < 48u; ++x) {
                if (x < 16u || x >= 32u || y < 16u || y >= 32u) {
                    const std::size_t off = (std::size_t(y) * 48u + x) * 4u;
                    out[off + 0] = 230u;
                    out[off + 1] = 40u;
                    out[off + 2] = 200u;
                    out[off + 3] = 255u;
                }
            }
        }
        return out;
    }

    std::vector<std::uint8_t> solid_rgba(unsigned w, unsigned h, std::array<std::uint8_t, 4> c) {
        std::vector<std::uint8_t> out(std::size_t(w) * h * 4u);
        for (std::size_t i = 0; i < std::size_t(w) * h; ++i) {
            std::memcpy(out.data() + i * 4u, c.data(), 4u);
        }
        return out;
    }

    // Builds a synthetic 64x64 BC7 KTX2 whose mip levels have distinct solid colors so mipmap upload & sampling
    // are verified deterministically: level 0 = red, level 1 = green, level 2 (16x16) .. level 6 = blue.
    std::vector<std::uint8_t> make_distinct_mip_bc7_ktx2() {
        constexpr std::array<std::array<std::uint8_t, 4>, 7> colors{{
            {230, 30, 30, 255}, // 64x64: red
            {30, 220, 40, 255}, // 32x32: green
            {30, 60, 240, 255}, // 16x16: blue
            {30, 60, 240, 255}, // 8x8:   blue
            {30, 60, 240, 255}, // 4x4:   blue
            {30, 60, 240, 255}, // 2x2:   blue
            {30, 60, 240, 255}, // 1x1:   blue
        }};
        std::vector<std::vector<std::uint8_t>> encoded;
        weft::cook::EncodeOptions enc{weft::cook::QualityPreset::Fast, 0.0f, 1u};
        for (unsigned lvl = 0; lvl < colors.size(); ++lvl) {
            const unsigned side = std::max(1u, 64u >> lvl);
            auto blk = weft::cook::encode_gpu_level(weft::paint::GpuFormat::Bc7Unorm, side, side,
                                                    solid_rgba(side, side, colors[lvl]), enc);
            require(blk.has_value(), "encode synthetic mip level");
            encoded.push_back(std::move(*blk));
        }
        std::vector<std::span<const std::uint8_t>> spans;
        for (const auto& e : encoded) {
            spans.emplace_back(e);
        }
        return weft::view_codecs::encode_ktx2(weft::paint::GpuFormat::Bc7Unorm, 64u, 64u, spans);
    }

    std::vector<std::uint8_t> cook_png_to(const std::vector<std::uint8_t>& png, weft::paint::GpuFormat fmt) {
        weft::cook::CookImageOptions opts;
        opts.format = fmt;
        opts.quality = weft::cook::QualityPreset::Balanced;
        opts.generate_mips = true;
        opts.min_side = 16;
        const auto res = weft::cook::cook_image_bytes(png, opts);
        require(res.status == weft::cook::CookStatus::Cooked, "cook test asset: " + res.reason);
        return res.ktx2_bytes;
    }

    struct FileMap {
        std::map<std::string, std::vector<std::uint8_t>> files;

        static weft_result read_cb(void* user, const char* path, std::size_t bytes,
                                   weft_resource_writer* writer) noexcept {
            const auto& self = *static_cast<const FileMap*>(user);
            const auto it = self.files.find(std::string(path, bytes));
            if (it == self.files.end()) {
                return WEFT_OK;
            }
            return weft_resource_writer_set(writer, it->second.data(), it->second.size());
        }
    };

    struct Page {
        weft_runtime* runtime{};
        weft_view_handle view{};
        FileMap resources;

        Page(weft_runtime* shared_runtime, std::string_view script, const std::string& css,
             std::map<std::string, std::vector<std::uint8_t>> files)
            : runtime(shared_runtime) {
            resources.files = std::move(files);
            const weft_view_desc desc{sizeof(desc), 0, float(width), float(height), 1, 0};
            ok(weft_view_create(runtime, &desc, &view), "view");
            ok(weft_view_set_resource_reader(runtime, view, &FileMap::read_cb, &resources), "resource reader");
            const weft_script s{"page.js", 7, script.data(), script.size()};
            const weft_page_desc page{sizeof(page), 0, &s, 1, 0, css.data(), css.size(), nullptr, 0, nullptr, 0};
            const auto loaded = weft_view_load(runtime, view, &page);
            if (loaded != WEFT_OK) {
                std::string detail;
                weft_view_drain_diagnostics(
                    runtime, view,
                    [](void* user, weft_view_handle, const weft_diagnostic* d) {
                        auto& out = *static_cast<std::string*>(user);
                        if (!out.empty()) {
                            out += " | ";
                        }
                        out.append(d->message, d->message_size);
                    },
                    &detail, nullptr);
                throw std::runtime_error(std::string("load: ") + weft_result_string(loaded) +
                                         (detail.empty() ? std::string{} : (" (" + detail + ")")));
            }
        }

        ~Page() {
            weft_view_destroy(runtime, view);
        }

        weft_view_frame* frame(double t = 0.016) {
            ok(weft_view_advance(runtime, view, t), "advance");
            weft_view_frame* f{};
            ok(weft_view_acquire_frame(runtime, view, &f), "acquire frame");
            return f;
        }
    };

    constexpr std::string_view page_images_script = R"JS(
      const root = document.getElementById('root');
      const img = document.createElement('img');
      img.className = 'hero-img';
      img.src = 'hero.png';
      root.appendChild(img);

      const bg3 = document.createElement('div');
      bg3.className = 'bg-bc3';
      root.appendChild(bg3);

      const bg1 = document.createElement('div');
      bg1.className = 'bg-bc1';
      root.appendChild(bg1);

      const masked = document.createElement('div');
      masked.className = 'masked';
      root.appendChild(masked);

      const bordered = document.createElement('div');
      bordered.className = 'bordered';
      root.appendChild(bordered);

      const mipFull = document.createElement('img');
      mipFull.className = 'mip-full';
      mipFull.src = 'mip.png';
      root.appendChild(mipFull);

      const mipSmall = document.createElement('img');
      mipSmall.className = 'mip-small';
      mipSmall.src = 'mip.png';
      root.appendChild(mipSmall);
    )JS";

    const std::string page_images_css =
        "#root{position:relative;width:100%;height:100%}"
        ".hero-img{position:absolute;left:10px;top:10px;width:64px;height:64px}"
        ".bg-bc3{position:absolute;left:84px;top:10px;width:64px;height:64px;background-image:url(hero3.png);"
        "background-size:100% 100%}"
        ".bg-bc1{position:absolute;left:158px;top:10px;width:64px;height:64px;background-image:url(opaque.png);"
        "background-size:100% 100%}"
        ".masked{position:absolute;left:232px;top:10px;width:64px;height:64px;background-color:#ffdd22;"
        "mask-image:url(mask.png);mask-size:100% 100%}"
        ".bordered{position:absolute;left:10px;top:90px;width:80px;height:80px;border:16px solid transparent;"
        "border-image-source:url(border.png);border-image-slice:16;border-image-width:16px;"
        "border-image-repeat:stretch}"
        ".mip-full{position:absolute;left:110px;top:90px;width:64px;height:64px}"
        ".mip-small{position:absolute;left:190px;top:90px;width:8px;height:8px}";

    constexpr std::string_view external_bc_script = R"JS(
      const root = document.getElementById('root');
      for (const cls of ['lin', 'srgb-full', 'srgb-small']) {
        const d = document.createElement('div');
        d.className = cls;
        root.appendChild(d);
      }
    )JS";

    const std::string external_bc_css =
        "#root{position:relative;width:100%;height:100%}"
        ".lin{position:absolute;left:10px;top:10px;width:32px;height:32px;"
        "background:-weft-texture(ext_lin) 0 0 / 100% 100% no-repeat}"
        ".srgb-full{position:absolute;left:60px;top:10px;width:16px;height:16px;"
        "background:-weft-texture(ext_srgb) 0 0 / 100% 100% no-repeat}"
        ".srgb-small{position:absolute;left:90px;top:10px;width:4px;height:4px;"
        "background:-weft-texture(ext_srgb) 0 0 / 100% 100% no-repeat}";

    weft_render_info info_of(weft_renderer* r) {
        weft_render_info i{};
        i.struct_size = sizeof(i);
        ok(weft_renderer_get_info(r, &i), "get_info");
        return i;
    }

    weft_render_handle prepare_scene(weft_renderer* r, const weft_view_frame* f,
                                     const std::vector<weft_render_scene_texture>& tex = {}) {
        const weft_render_scene_frame sf{sizeof(sf), WEFT_RENDER_ABI_VERSION,   f, 0,
                                         std::uint32_t(tex.size()), tex.data()};
        weft_render_handle h{};
        ok(weft_renderer_prepare_scene(r, &sf, &h), "prepare_scene");
        return h;
    }

    weft_render_scene_texture bind_tex(const char* name, weft_render_handle h) {
        return {name, std::uint32_t(std::strlen(name)), 0, h};
    }

    // Builds 5 encoded BC7 mip levels (16x16 -> 1x1) for external texture tests:
    // level 0 = encoded sRGB (200, 100, 50, 255), level 1 = green, level 2 (4x4) .. level 4 = (40, 80, 230, 255).
    std::vector<std::vector<std::uint8_t>> make_external_bc7_mips() {
        constexpr std::array<std::array<std::uint8_t, 4>, 5> colors{{
            {200, 100, 50, 255}, // 16x16
            {40, 200, 60, 255},  // 8x8
            {40, 80, 230, 255},  // 4x4
            {40, 80, 230, 255},  // 2x2
            {40, 80, 230, 255},  // 1x1
        }};
        std::vector<std::vector<std::uint8_t>> out;
        weft::cook::EncodeOptions enc{weft::cook::QualityPreset::Fast, 0.0f, 1u};
        for (unsigned lvl = 0; lvl < colors.size(); ++lvl) {
            const unsigned side = std::max(1u, 16u >> lvl);
            auto blk = weft::cook::encode_gpu_level(weft::paint::GpuFormat::Bc7Unorm, side, side,
                                                    solid_rgba(side, side, colors[lvl]), enc);
            require(blk.has_value(), "encode external BC7 mip");
            out.push_back(std::move(*blk));
        }
        return out;
    }

    void verify_page_ktx2_pixels(const Pixels& ktx2_pixels, const Pixels& png_pixels, const char* backend_name) {
        // 1. <img> BC7 matches PNG reference closely.
        const double rmse_img = region_rmse(ktx2_pixels, png_pixels, 10, 10, 64, 64);
        require(rmse_img < 6.0, std::string(backend_name) + " BC7 <img> RMSE=" + std::to_string(rmse_img));
        // 2. background-image BC3 matches PNG reference closely.
        const double rmse_bc3 = region_rmse(ktx2_pixels, png_pixels, 84, 10, 64, 64);
        require(rmse_bc3 < 9.0, std::string(backend_name) + " BC3 background RMSE=" + std::to_string(rmse_bc3));
        // 3. background-image BC1 matches PNG reference AND upper half pure black is opaque (0,0,0,255), NOT backdrop!
        const double rmse_bc1 = region_rmse(ktx2_pixels, png_pixels, 158, 10, 64, 64);
        require(rmse_bc1 < 9.0, std::string(backend_name) + " BC1 background RMSE=" + std::to_string(rmse_bc1));
        require(close_rgba(pixel_bgra(ktx2_pixels, 190, 22), {0, 0, 0, 255}, 4),
                std::string(backend_name) + " BC1 opaque black stayed opaque (not transparent over backdrop)");
        // 4. mask-image BC7: inner center is yellow (#ffdd22 -> BGRA 34, 221, 255, 255), outer corner is backdrop.
        const double rmse_mask = region_rmse(ktx2_pixels, png_pixels, 232, 10, 64, 64);
        require(rmse_mask < 6.0, std::string(backend_name) + " BC7 mask-image RMSE=" + std::to_string(rmse_mask));
        require(close_rgba(pixel_bgra(ktx2_pixels, 264, 42), {34, 221, 255, 255}, 6),
                std::string(backend_name) + " BC7 mask center visible");
        require(close_rgba(pixel_bgra(ktx2_pixels, 236, 14), backdrop, 4),
                std::string(backend_name) + " BC7 mask outer masked out");
        // 5. border-image BC7: border edge is magenta, center is backdrop.
        const double rmse_border = region_rmse(ktx2_pixels, png_pixels, 10, 90, 80, 80);
        require(rmse_border < 6.0, std::string(backend_name) + " BC7 border-image RMSE=" + std::to_string(rmse_border));
        require(close_rgba(pixel_bgra(ktx2_pixels, 50, 98), {200, 40, 230, 255}, 8),
                std::string(backend_name) + " BC7 border edge visible");
        require(close_rgba(pixel_bgra(ktx2_pixels, 50, 130), backdrop, 4),
                std::string(backend_name) + " BC7 border center clear");
        // 6. Multi-level mipmap check (accounting for scene.hlsl's -0.5 Skia MipSharpening bias):
        //    64x64 samples level 0 (red: BGRA 30, 30, 230, 255),
        //    8x8 (LOD 2.5) blends levels 2 & 3 (blue: BGRA 240, 60, 30, 255)!
        const auto mip0_px = pixel_bgra(ktx2_pixels, 142, 122);
        const auto mip2_px = pixel_bgra(ktx2_pixels, 194, 94);
        require(close_rgba(mip0_px, {30, 30, 230, 255}, 12),
                std::string(backend_name) + " KTX2 64x64 samples mip level 0 (red)");
        require(close_rgba(mip2_px, {240, 60, 30, 255}, 16),
                std::string(backend_name) + " KTX2 8x8 samples mip levels 2-3 (blue)");
    }

    void verify_external_bc_pixels(const Pixels& p, const char* backend_name) {
        // Linear BC7 (0, 255, 0, 255) -> linear green 1.0 -> encoded sRGB green (BGRA 0, 255, 0, 255).
        require(close_rgba(pixel_bgra(p, 26, 26), {0, 255, 0, 255}, 8),
                std::string(backend_name) + " external BC7_UNORM green");
        // sRGB BC7 level 0: hardware sRGB decode then shader sRGB encode round-trips (200, 100, 50) -> BGRA (50, 100, 200).
        require(close_rgba(pixel_bgra(p, 68, 18), {50, 100, 200, 255}, 10),
                std::string(backend_name) + " external BC7_UNORM_SRGB level 0");
        // sRGB BC7 shrunk to 4x4: samples mip level 2 -> (40, 80, 230) -> BGRA (230, 80, 40).
        require(close_rgba(pixel_bgra(p, 92, 12), {230, 80, 40, 255}, 14),
                std::string(backend_name) + " external BC7_UNORM_SRGB mip level 2");
    }

    // D3D11 (WARP) harness.
    struct D3D11Harness {
        ComPtr<ID3D11Device> device;
        ComPtr<ID3D11DeviceContext> context;
        weft_render_d3d11* backend{};
        weft_renderer* renderer{};
        weft_render_external_backend external{};
        std::uint64_t serial{};

        D3D11Harness() {
            const D3D_FEATURE_LEVEL levels[]{D3D_FEATURE_LEVEL_11_0};
            require(
                SUCCEEDED(D3D11CreateDevice(nullptr, D3D_DRIVER_TYPE_WARP, nullptr, D3D11_CREATE_DEVICE_BGRA_SUPPORT,
                                            levels, 1, D3D11_SDK_VERSION, &device, nullptr, &context)),
                "D3D11 WARP device");
            const weft_render_d3d11_desc desc{sizeof(desc), WEFT_RENDER_ABI_VERSION, device.Get(), queue_id, 0};
            weft_render_backend table{};
            ok(weft_render_d3d11_create(&desc, &backend, &table), "d3d11 create");
            ok(weft_renderer_create(&table, nullptr, &renderer), "d3d11 renderer");
            ok(weft_render_d3d11_external(backend, &external), "d3d11 external");
            ok(weft_renderer_install_external_backend(renderer, &external), "d3d11 install external");
        }

        ~D3D11Harness() {
            weft_renderer_destroy(renderer);
            weft_render_d3d11_destroy(backend);
        }

        ComPtr<ID3D11ShaderResourceView> make_bc7_srv(DXGI_FORMAT fmt, unsigned w, unsigned h,
                                                      const std::vector<std::vector<std::uint8_t>>& mips) {
            D3D11_TEXTURE2D_DESC desc{};
            desc.Width = w;
            desc.Height = h;
            desc.MipLevels = UINT(mips.size());
            desc.ArraySize = 1;
            desc.Format = fmt;
            desc.SampleDesc.Count = 1;
            desc.BindFlags = D3D11_BIND_SHADER_RESOURCE;
            std::vector<D3D11_SUBRESOURCE_DATA> init;
            for (std::size_t k = 0; k < mips.size(); ++k) {
                const unsigned lw = std::max(1u, w >> k);
                const auto row = weft::paint::gpu_format_row_bytes(weft::paint::GpuFormat::Bc7Unorm, lw);
                init.push_back({mips[k].data(), UINT(row), 0});
            }
            ComPtr<ID3D11Texture2D> tex;
            ComPtr<ID3D11ShaderResourceView> srv;
            require(SUCCEEDED(device->CreateTexture2D(&desc, init.data(), &tex)) &&
                        SUCCEEDED(device->CreateShaderResourceView(tex.Get(), nullptr, &srv)),
                    "D3D11 BC7 SRV");
            return srv;
        }

        weft_render_result draw_into(weft_render_handle prepared, Pixels& out) {
            D3D11_TEXTURE2D_DESC desc{};
            desc.Width = width;
            desc.Height = height;
            desc.MipLevels = desc.ArraySize = 1;
            desc.Format = DXGI_FORMAT_B8G8R8A8_UNORM;
            desc.SampleDesc.Count = 1;
            desc.BindFlags = D3D11_BIND_RENDER_TARGET;
            ComPtr<ID3D11Texture2D> target;
            ComPtr<ID3D11RenderTargetView> rtv;
            require(SUCCEEDED(device->CreateTexture2D(&desc, nullptr, &target)) &&
                        SUCCEEDED(device->CreateRenderTargetView(target.Get(), nullptr, &rtv)),
                    "D3D11 target");
            const float clear_rgba[]{backdrop[2] / 255.f, backdrop[1] / 255.f, backdrop[0] / 255.f, 1.f};
            context->ClearRenderTargetView(rtv.Get(), clear_rgba);

            const auto info = info_of(renderer);
            void* cmd = nullptr;
            weft_render_d3d11_pass payload{
                sizeof(payload), WEFT_RENDER_ABI_VERSION, nullptr, rtv.Get(), &cmd, 0, 0, {}};
            const weft_render_pass pass{sizeof(pass), WEFT_RENDER_ABI_VERSION, info.identity, width, height,
                                        WEFT_RENDER_TARGET_LINEAR_BGRA8, 1, &payload, sizeof(payload)};
            weft_render_handle use{};
            const auto res = weft_renderer_encode(renderer, prepared, &pass, &use);
            if (res != WEFT_RENDER_OK) {
                return res;
            }
            ok(weft_renderer_notify_submitted(renderer, use, queue_id, ++serial), "d3d11 submitted");
            ok(weft_renderer_notify_completed(renderer, info.identity.device_epoch, queue_id, serial),
               "d3d11 completed");

            desc.BindFlags = 0;
            desc.Usage = D3D11_USAGE_STAGING;
            desc.CPUAccessFlags = D3D11_CPU_ACCESS_READ;
            ComPtr<ID3D11Texture2D> staging;
            require(SUCCEEDED(device->CreateTexture2D(&desc, nullptr, &staging)), "D3D11 staging");
            context->CopyResource(staging.Get(), target.Get());
            D3D11_MAPPED_SUBRESOURCE mapped{};
            require(SUCCEEDED(context->Map(staging.Get(), 0, D3D11_MAP_READ, 0, &mapped)), "D3D11 map");
            out.resize(std::size_t(width) * height * 4u);
            for (unsigned y = 0; y < height; ++y) {
                std::memcpy(out.data() + std::size_t(y) * width * 4u,
                            static_cast<const std::uint8_t*>(mapped.pData) + std::size_t(y) * mapped.RowPitch,
                            width * 4u);
            }
            context->Unmap(staging.Get(), 0);
            return WEFT_RENDER_OK;
        }
    };

    // D3D12 (WARP + debug layer) harness.
    struct D3D12Harness {
        ComPtr<ID3D12Device> device;
        ComPtr<ID3D12CommandQueue> queue;
        ComPtr<ID3D12CommandAllocator> allocator;
        ComPtr<ID3D12GraphicsCommandList> list;
        ComPtr<ID3D12Fence> fence;
        ComPtr<ID3D12InfoQueue> messages;
        HANDLE event{};
        std::uint64_t fence_val{};
        weft_render_d3d12* backend{};
        weft_renderer* renderer{};
        weft_render_external_backend external{};
        std::uint64_t serial{};

        bool open() {
            ComPtr<ID3D12Debug> debug;
            if (SUCCEEDED(D3D12GetDebugInterface(IID_PPV_ARGS(&debug)))) {
                debug->EnableDebugLayer();
            }
            ComPtr<IDXGIFactory4> factory;
            ComPtr<IDXGIAdapter> warp;
            if (FAILED(CreateDXGIFactory2(0, IID_PPV_ARGS(&factory))) ||
                FAILED(factory->EnumWarpAdapter(IID_PPV_ARGS(&warp))) ||
                FAILED(D3D12CreateDevice(warp.Get(), D3D_FEATURE_LEVEL_11_0, IID_PPV_ARGS(&device)))) {
                return false;
            }
            if (debug) {
                (void)device.As(&messages);
            }
            D3D12_COMMAND_QUEUE_DESC qd{};
            qd.Type = D3D12_COMMAND_LIST_TYPE_DIRECT;
            require(SUCCEEDED(device->CreateCommandQueue(&qd, IID_PPV_ARGS(&queue))) &&
                        SUCCEEDED(
                            device->CreateCommandAllocator(D3D12_COMMAND_LIST_TYPE_DIRECT, IID_PPV_ARGS(&allocator))) &&
                        SUCCEEDED(device->CreateCommandList(0, D3D12_COMMAND_LIST_TYPE_DIRECT, allocator.Get(), nullptr,
                                                            IID_PPV_ARGS(&list))) &&
                        SUCCEEDED(list->Close()) &&
                        SUCCEEDED(device->CreateFence(0, D3D12_FENCE_FLAG_NONE, IID_PPV_ARGS(&fence))),
                    "D3D12 command queue & fence");
            event = CreateEventW(nullptr, FALSE, FALSE, nullptr);

            const weft_render_d3d12_desc desc{sizeof(desc), WEFT_RENDER_ABI_VERSION, device.Get(), queue_id, 0};
            weft_render_backend table{};
            ok(weft_render_d3d12_create(&desc, &backend, &table), "d3d12 create");
            ok(weft_renderer_create(&table, nullptr, &renderer), "d3d12 renderer");
            ok(weft_render_d3d12_external(backend, &external), "d3d12 external");
            ok(weft_renderer_install_external_backend(renderer, &external), "d3d12 install external");
            return true;
        }

        ~D3D12Harness() {
            if (renderer) {
                weft_renderer_destroy(renderer);
            }
            if (backend) {
                weft_render_d3d12_destroy(backend);
            }
            if (event) {
                CloseHandle(event);
            }
        }

        void check_messages() {
            if (!messages) {
                return;
            }
            std::string errors;
            for (UINT64 i = 0; i < messages->GetNumStoredMessages(); ++i) {
                SIZE_T sz{};
                messages->GetMessage(i, nullptr, &sz);
                std::vector<std::byte> buf(sz);
                auto* m = reinterpret_cast<D3D12_MESSAGE*>(buf.data());
                messages->GetMessage(i, m, &sz);
                if (m->Severity == D3D12_MESSAGE_SEVERITY_ERROR || m->Severity == D3D12_MESSAGE_SEVERITY_CORRUPTION) {
                    errors.append(m->pDescription, m->DescriptionByteLength ? m->DescriptionByteLength - 1 : 0);
                    errors += '\n';
                }
            }
            messages->ClearStoredMessages();
            require(errors.empty(), "D3D12 debug layer errors:\n" + errors);
        }

        ID3D12GraphicsCommandList* begin() {
            require(SUCCEEDED(allocator->Reset()) && SUCCEEDED(list->Reset(allocator.Get(), nullptr)), "d3d12 begin");
            return list.Get();
        }

        void finish() {
            require(SUCCEEDED(list->Close()), "d3d12 close");
            ID3D12CommandList* lists[]{list.Get()};
            queue->ExecuteCommandLists(1, lists);
            require(SUCCEEDED(queue->Signal(fence.Get(), ++fence_val)), "d3d12 signal");
            require(SUCCEEDED(fence->SetEventOnCompletion(fence_val, event)), "d3d12 event");
            WaitForSingleObject(event, INFINITE);
            check_messages();
        }

        void transition(ID3D12Resource* res, D3D12_RESOURCE_STATES from, D3D12_RESOURCE_STATES to) {
            D3D12_RESOURCE_BARRIER b{};
            b.Type = D3D12_RESOURCE_BARRIER_TYPE_TRANSITION;
            b.Transition.pResource = res;
            b.Transition.Subresource = D3D12_RESOURCE_BARRIER_ALL_SUBRESOURCES;
            b.Transition.StateBefore = from;
            b.Transition.StateAfter = to;
            list->ResourceBarrier(1, &b);
        }

        ComPtr<ID3D12Resource> buffer(UINT64 size, D3D12_HEAP_TYPE type) {
            D3D12_HEAP_PROPERTIES heap{};
            heap.Type = type;
            D3D12_RESOURCE_DESC desc{};
            desc.Dimension = D3D12_RESOURCE_DIMENSION_BUFFER;
            desc.Width = size;
            desc.Height = 1;
            desc.DepthOrArraySize = 1;
            desc.MipLevels = 1;
            desc.SampleDesc.Count = 1;
            desc.Layout = D3D12_TEXTURE_LAYOUT_ROW_MAJOR;
            ComPtr<ID3D12Resource> out;
            const auto state =
                type == D3D12_HEAP_TYPE_UPLOAD ? D3D12_RESOURCE_STATE_GENERIC_READ : D3D12_RESOURCE_STATE_COPY_DEST;
            require(SUCCEEDED(device->CreateCommittedResource(&heap, D3D12_HEAP_FLAG_NONE, &desc, state, nullptr,
                                                              IID_PPV_ARGS(&out))),
                    "d3d12 buffer");
            return out;
        }

        ComPtr<ID3D12Resource> make_bc7_resource(DXGI_FORMAT fmt, unsigned w, unsigned h,
                                                 const std::vector<std::vector<std::uint8_t>>& mips) {
            D3D12_HEAP_PROPERTIES heap{};
            heap.Type = D3D12_HEAP_TYPE_DEFAULT;
            D3D12_RESOURCE_DESC desc{};
            desc.Dimension = D3D12_RESOURCE_DIMENSION_TEXTURE2D;
            desc.Width = w;
            desc.Height = h;
            desc.DepthOrArraySize = 1;
            desc.MipLevels = UINT16(mips.size());
            desc.Format = fmt;
            desc.SampleDesc.Count = 1;
            ComPtr<ID3D12Resource> tex;
            require(SUCCEEDED(device->CreateCommittedResource(&heap, D3D12_HEAP_FLAG_NONE, &desc,
                                                              D3D12_RESOURCE_STATE_COPY_DEST, nullptr,
                                                              IID_PPV_ARGS(&tex))),
                    "d3d12 BC7 resource");

            std::vector<D3D12_PLACED_SUBRESOURCE_FOOTPRINT> footprints(mips.size());
            std::vector<UINT> num_rows(mips.size());
            std::vector<UINT64> row_sizes(mips.size());
            UINT64 total_bytes{};
            device->GetCopyableFootprints(&desc, 0, UINT(mips.size()), 0, footprints.data(), num_rows.data(),
                                          row_sizes.data(), &total_bytes);

            auto upload = buffer(total_bytes, D3D12_HEAP_TYPE_UPLOAD);
            void* mapped{};
            require(SUCCEEDED(upload->Map(0, nullptr, &mapped)), "map BC7 upload");
            for (std::size_t k = 0; k < mips.size(); ++k) {
                auto* dst = static_cast<std::uint8_t*>(mapped) + footprints[k].Offset;
                const auto* src = mips[k].data();
                for (UINT r = 0; r < num_rows[k]; ++r) {
                    std::memcpy(dst + std::size_t(r) * footprints[k].Footprint.RowPitch,
                                src + std::size_t(r) * row_sizes[k], std::size_t(row_sizes[k]));
                }
            }
            upload->Unmap(0, nullptr);

            begin();
            for (std::size_t k = 0; k < mips.size(); ++k) {
                D3D12_TEXTURE_COPY_LOCATION from{upload.Get(), D3D12_TEXTURE_COPY_TYPE_PLACED_FOOTPRINT, {}};
                from.PlacedFootprint = footprints[k];
                D3D12_TEXTURE_COPY_LOCATION to{tex.Get(), D3D12_TEXTURE_COPY_TYPE_SUBRESOURCE_INDEX, {}};
                to.SubresourceIndex = UINT(k);
                list->CopyTextureRegion(&to, 0, 0, 0, &from, nullptr);
            }
            transition(tex.Get(), D3D12_RESOURCE_STATE_COPY_DEST, D3D12_RESOURCE_STATE_PIXEL_SHADER_RESOURCE);
            finish();
            return tex;
        }

        weft_render_result draw_into(weft_render_handle prepared, Pixels& out) {
            D3D12_HEAP_PROPERTIES heap{};
            heap.Type = D3D12_HEAP_TYPE_DEFAULT;
            D3D12_RESOURCE_DESC desc{};
            desc.Dimension = D3D12_RESOURCE_DIMENSION_TEXTURE2D;
            desc.Width = width;
            desc.Height = height;
            desc.DepthOrArraySize = 1;
            desc.MipLevels = 1;
            desc.Format = DXGI_FORMAT_B8G8R8A8_UNORM;
            desc.SampleDesc.Count = 1;
            desc.Flags = D3D12_RESOURCE_FLAG_ALLOW_RENDER_TARGET;
            ComPtr<ID3D12Resource> target;
            require(SUCCEEDED(device->CreateCommittedResource(&heap, D3D12_HEAP_FLAG_NONE, &desc,
                                                              D3D12_RESOURCE_STATE_RENDER_TARGET, nullptr,
                                                              IID_PPV_ARGS(&target))),
                    "d3d12 target");

            D3D12_DESCRIPTOR_HEAP_DESC hd{};
            hd.Type = D3D12_DESCRIPTOR_HEAP_TYPE_RTV;
            hd.NumDescriptors = 1;
            ComPtr<ID3D12DescriptorHeap> rtvs;
            require(SUCCEEDED(device->CreateDescriptorHeap(&hd, IID_PPV_ARGS(&rtvs))), "d3d12 rtv heap");
            const auto rtv = rtvs->GetCPUDescriptorHandleForHeapStart();
            device->CreateRenderTargetView(target.Get(), nullptr, rtv);
            const float clear_rgba[]{backdrop[2] / 255.f, backdrop[1] / 255.f, backdrop[0] / 255.f, 1.f};
            begin()->ClearRenderTargetView(rtv, clear_rgba, 0, nullptr);
            finish();

            const auto info = info_of(renderer);
            auto* cmd = begin();
            weft_render_d3d12_pass payload{
                sizeof(payload), WEFT_RENDER_ABI_VERSION, cmd, target.Get(), 0, 0, {}};
            const weft_render_pass pass{sizeof(pass), WEFT_RENDER_ABI_VERSION, info.identity, width, height,
                                        WEFT_RENDER_TARGET_LINEAR_BGRA8, 1, &payload, sizeof(payload)};
            weft_render_handle use{};
            const auto res = weft_renderer_encode(renderer, prepared, &pass, &use);
            if (res != WEFT_RENDER_OK) {
                require(SUCCEEDED(list->Close()), "close failed list");
                check_messages();
                return res;
            }
            finish();
            ok(weft_renderer_notify_submitted(renderer, use, queue_id, ++serial), "d3d12 submitted");
            ok(weft_renderer_notify_completed(renderer, info.identity.device_epoch, queue_id, serial),
               "d3d12 completed");

            D3D12_PLACED_SUBRESOURCE_FOOTPRINT fp{};
            UINT64 bytes{};
            device->GetCopyableFootprints(&desc, 0, 1, 0, &fp, nullptr, nullptr, &bytes);
            auto readback = buffer(bytes, D3D12_HEAP_TYPE_READBACK);
            begin();
            transition(target.Get(), D3D12_RESOURCE_STATE_RENDER_TARGET, D3D12_RESOURCE_STATE_COPY_SOURCE);
            D3D12_TEXTURE_COPY_LOCATION from{target.Get(), D3D12_TEXTURE_COPY_TYPE_SUBRESOURCE_INDEX, {}};
            D3D12_TEXTURE_COPY_LOCATION to{readback.Get(), D3D12_TEXTURE_COPY_TYPE_PLACED_FOOTPRINT, {}};
            to.PlacedFootprint = fp;
            list->CopyTextureRegion(&to, 0, 0, 0, &from, nullptr);
            transition(target.Get(), D3D12_RESOURCE_STATE_COPY_SOURCE, D3D12_RESOURCE_STATE_RENDER_TARGET);
            finish();

            void* mapped{};
            require(SUCCEEDED(readback->Map(0, nullptr, &mapped)), "d3d12 readback map");
            out.resize(std::size_t(width) * height * 4u);
            for (unsigned y = 0; y < height; ++y) {
                std::memcpy(out.data() + std::size_t(y) * width * 4u,
                            static_cast<const std::uint8_t*>(mapped) + std::size_t(y) * fp.Footprint.RowPitch,
                            width * 4u);
            }
            readback->Unmap(0, nullptr);
            check_messages();
            return WEFT_RENDER_OK;
        }
    };

#ifdef WEFT_TEST_VULKAN
    namespace vk = weft::render::vulkan;

    std::uint64_t u64(const void* handle) {
        return std::uint64_t(reinterpret_cast<std::uintptr_t>(handle));
    }

    struct VulkanHarness {
        std::unique_ptr<vk::Device> device;
        VkCommandPool pool{};
        VkCommandBuffer command{};
        VkFence fence{};
        vk::Image target;
        vk::Buffer readback;
        weft_render_vulkan* backend{};
        weft_renderer* renderer{};
        weft_render_external_backend external{};
        std::uint64_t serial{};

        bool open() {
            std::string unavailable;
            device = vk::Device::open({}, unavailable);
            if (!device) {
                std::cout << "Vulkan skipped: " << unavailable << '\n';
                return false;
            }
            auto& d = *device;
            VkCommandPoolCreateInfo pi{};
            pi.sType = VK_STRUCTURE_TYPE_COMMAND_POOL_CREATE_INFO;
            pi.flags = VK_COMMAND_POOL_CREATE_RESET_COMMAND_BUFFER_BIT;
            pi.queueFamilyIndex = d.queue_family;
            vk::check(d.vkd.vkCreateCommandPool(d.device, &pi, nullptr, &pool), "vkCreateCommandPool");
            VkCommandBufferAllocateInfo ai{};
            ai.sType = VK_STRUCTURE_TYPE_COMMAND_BUFFER_ALLOCATE_INFO;
            ai.commandPool = pool;
            ai.level = VK_COMMAND_BUFFER_LEVEL_PRIMARY;
            ai.commandBufferCount = 1;
            vk::check(d.vkd.vkAllocateCommandBuffers(d.device, &ai, &command), "vkAllocateCommandBuffers");
            VkFenceCreateInfo fi{};
            fi.sType = VK_STRUCTURE_TYPE_FENCE_CREATE_INFO;
            vk::check(d.vkd.vkCreateFence(d.device, &fi, nullptr, &fence), "vkCreateFence");

            target = d.image(VK_FORMAT_B8G8R8A8_UNORM, width, height,
                             VK_IMAGE_USAGE_COLOR_ATTACHMENT_BIT | VK_IMAGE_USAGE_TRANSFER_SRC_BIT |
                                 VK_IMAGE_USAGE_TRANSFER_DST_BIT);
            readback = d.buffer(VkDeviceSize(width) * height * 4u, VK_BUFFER_USAGE_TRANSFER_DST_BIT, true);

            const weft_render_vulkan_desc desc{sizeof(desc),
                                               WEFT_RENDER_ABI_VERSION,
                                               u64(d.instance),
                                               u64(d.physical),
                                               u64(d.device),
                                               u64(d.queue),
                                               d.queue_family,
                                               0,
                                               reinterpret_cast<void*>(d.get_instance_proc),
                                               queue_id};
            weft_render_backend table{};
            ok(weft_render_vulkan_create(&desc, &backend, &table), "vk backend");
            ok(weft_renderer_create(&table, nullptr, &renderer), "vk renderer");
            ok(weft_render_vulkan_external(backend, &external), "vk external");
            ok(weft_renderer_install_external_backend(renderer, &external), "vk install external");
            return true;
        }

        ~VulkanHarness() {
            if (device) {
                device->vkd.vkDeviceWaitIdle(device->device);
            }
            if (renderer) {
                weft_renderer_destroy(renderer);
            }
            if (backend) {
                weft_render_vulkan_destroy(backend);
            }
            if (device) {
                device->destroy(target);
                device->destroy(readback);
                if (fence) {
                    device->vkd.vkDestroyFence(device->device, fence, nullptr);
                }
                if (pool) {
                    device->vkd.vkDestroyCommandPool(device->device, pool, nullptr);
                }
            }
        }

        vk::Image make_bc7_image(VkFormat fmt, unsigned w, unsigned h,
                                 const std::vector<std::vector<std::uint8_t>>& mips) {
            auto& d = *device;
            auto img = d.image(fmt, w, h, VK_IMAGE_USAGE_SAMPLED_BIT | VK_IMAGE_USAGE_TRANSFER_DST_BIT,
                               std::uint32_t(mips.size()));
            const std::size_t align = std::max<std::size_t>(16u, std::size_t(d.optimal_copy_offset_alignment));
            std::vector<std::size_t> offsets;
            std::size_t total = 0;
            for (const auto& m : mips) {
                total = (total + align - 1u) & ~(align - 1u);
                offsets.push_back(total);
                total += m.size();
            }
            auto staging = d.buffer(total, VK_BUFFER_USAGE_TRANSFER_SRC_BIT, true);
            for (std::size_t k = 0; k < mips.size(); ++k) {
                std::memcpy(static_cast<std::uint8_t*>(staging.mapped) + offsets[k], mips[k].data(), mips[k].size());
            }

            VkCommandBufferBeginInfo bi{};
            bi.sType = VK_STRUCTURE_TYPE_COMMAND_BUFFER_BEGIN_INFO;
            bi.flags = VK_COMMAND_BUFFER_USAGE_ONE_TIME_SUBMIT_BIT;
            vk::check(d.vkd.vkBeginCommandBuffer(command, &bi), "vk begin upload");
            vk::transition(d, command, img.image, VK_IMAGE_LAYOUT_UNDEFINED, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, 0,
                           VK_ACCESS_TRANSFER_WRITE_BIT, VK_PIPELINE_STAGE_TOP_OF_PIPE_BIT,
                           VK_PIPELINE_STAGE_TRANSFER_BIT);
            std::vector<VkBufferImageCopy> copies;
            for (std::size_t k = 0; k < mips.size(); ++k) {
                VkBufferImageCopy c{};
                c.bufferOffset = offsets[k];
                c.imageSubresource = {VK_IMAGE_ASPECT_COLOR_BIT, std::uint32_t(k), 0, 1};
                c.imageExtent = {std::max(1u, w >> k), std::max(1u, h >> k), 1};
                copies.push_back(c);
            }
            d.vkd.vkCmdCopyBufferToImage(command, staging.buffer, img.image, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL,
                                         std::uint32_t(copies.size()), copies.data());
            vk::transition(d, command, img.image, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL,
                           VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL, VK_ACCESS_TRANSFER_WRITE_BIT,
                           VK_ACCESS_SHADER_READ_BIT, VK_PIPELINE_STAGE_TRANSFER_BIT,
                           VK_PIPELINE_STAGE_FRAGMENT_SHADER_BIT);
            vk::check(d.vkd.vkEndCommandBuffer(command), "vk end upload");
            VkSubmitInfo si{};
            si.sType = VK_STRUCTURE_TYPE_SUBMIT_INFO;
            si.commandBufferCount = 1;
            si.pCommandBuffers = &command;
            vk::check(d.vkd.vkQueueSubmit(d.queue, 1, &si, fence), "vk submit upload");
            d.wait(fence);
            vk::check(d.vkd.vkResetFences(d.device, 1, &fence), "vk reset fence");
            d.destroy(staging);
            return img;
        }

        weft_render_result draw_into(weft_render_handle prepared, Pixels& out) {
            auto& d = *device;
            const auto info = info_of(renderer);

            VkCommandBufferBeginInfo bi{};
            bi.sType = VK_STRUCTURE_TYPE_COMMAND_BUFFER_BEGIN_INFO;
            bi.flags = VK_COMMAND_BUFFER_USAGE_ONE_TIME_SUBMIT_BIT;
            vk::check(d.vkd.vkBeginCommandBuffer(command, &bi), "vk begin");
            vk::transition(d, command, target.image, VK_IMAGE_LAYOUT_UNDEFINED, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, 0,
                           VK_ACCESS_TRANSFER_WRITE_BIT, VK_PIPELINE_STAGE_TOP_OF_PIPE_BIT,
                           VK_PIPELINE_STAGE_TRANSFER_BIT);
            const VkClearColorValue clear_val{{backdrop[2] / 255.f, backdrop[1] / 255.f, backdrop[0] / 255.f, 1.f}};
            const VkImageSubresourceRange range{VK_IMAGE_ASPECT_COLOR_BIT, 0, 1, 0, 1};
            d.vkd.vkCmdClearColorImage(command, target.image, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, &clear_val, 1,
                                       &range);
            vk::transition(d, command, target.image, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL,
                           VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL, VK_ACCESS_TRANSFER_WRITE_BIT,
                           VK_ACCESS_COLOR_ATTACHMENT_READ_BIT | VK_ACCESS_COLOR_ATTACHMENT_WRITE_BIT,
                           VK_PIPELINE_STAGE_TRANSFER_BIT, VK_PIPELINE_STAGE_COLOR_ATTACHMENT_OUTPUT_BIT);

            weft_render_vulkan_pass payload{sizeof(payload),
                                            WEFT_RENDER_ABI_VERSION,
                                            u64(d.device),
                                            u64(command),
                                            u64(target.view),
                                            0,
                                            0,
                                            {},
                                            u64(target.image)};
            const weft_render_pass pass{sizeof(pass), WEFT_RENDER_ABI_VERSION, info.identity, width, height,
                                        WEFT_RENDER_TARGET_LINEAR_BGRA8, 1, &payload, sizeof(payload)};
            weft_render_handle use{};
            const auto res = weft_renderer_encode(renderer, prepared, &pass, &use);
            if (res != WEFT_RENDER_OK) {
                vk::check(d.vkd.vkEndCommandBuffer(command), "vk end failed");
                return res;
            }

            vk::transition(d, command, target.image, VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL,
                           VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL, VK_ACCESS_COLOR_ATTACHMENT_WRITE_BIT,
                           VK_ACCESS_TRANSFER_READ_BIT, VK_PIPELINE_STAGE_COLOR_ATTACHMENT_OUTPUT_BIT,
                           VK_PIPELINE_STAGE_TRANSFER_BIT);
            VkBufferImageCopy copy{};
            copy.imageSubresource = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 0, 1};
            copy.imageExtent = {width, height, 1};
            d.vkd.vkCmdCopyImageToBuffer(command, target.image, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL, readback.buffer,
                                         1, &copy);
            VkBufferMemoryBarrier host{};
            host.sType = VK_STRUCTURE_TYPE_BUFFER_MEMORY_BARRIER;
            host.srcAccessMask = VK_ACCESS_TRANSFER_WRITE_BIT;
            host.dstAccessMask = VK_ACCESS_HOST_READ_BIT;
            host.srcQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED;
            host.dstQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED;
            host.buffer = readback.buffer;
            host.size = VK_WHOLE_SIZE;
            d.vkd.vkCmdPipelineBarrier(command, VK_PIPELINE_STAGE_TRANSFER_BIT, VK_PIPELINE_STAGE_HOST_BIT, 0, 0,
                                       nullptr, 1, &host, 0, nullptr);
            vk::check(d.vkd.vkEndCommandBuffer(command), "vk end");

            VkSubmitInfo si{};
            si.sType = VK_STRUCTURE_TYPE_SUBMIT_INFO;
            si.commandBufferCount = 1;
            si.pCommandBuffers = &command;
            vk::check(d.vkd.vkQueueSubmit(d.queue, 1, &si, fence), "vk submit");
            ok(weft_renderer_notify_submitted(renderer, use, queue_id, ++serial), "vk submitted");
            d.wait(fence);
            vk::check(d.vkd.vkResetFences(d.device, 1, &fence), "vk reset fence");
            ok(weft_renderer_notify_completed(renderer, info.identity.device_epoch, queue_id, serial), "vk completed");
            out.resize(std::size_t(width) * height * 4u);
            std::memcpy(out.data(), readback.mapped, out.size());
            return WEFT_RENDER_OK;
        }
    };
#endif

    weft_render_result import_external(weft_renderer* renderer, const void* native, std::uint64_t native_size,
                                       unsigned w, unsigned h, std::uint32_t mips, std::uint32_t format,
                                       std::uint64_t id, weft_render_handle& out) {
        const weft_render_external_texture d{sizeof(d),
                                             WEFT_RENDER_EXTERNAL_ABI_VERSION,
                                             info_of(renderer).identity,
                                             id,
                                             1,
                                             w,
                                             h,
                                             format,
                                             WEFT_RENDER_EXTERNAL_LINEAR_PREMULTIPLIED,
                                             WEFT_RENDER_EXTERNAL_TOP_LEFT,
                                             WEFT_RENDER_EXTERNAL_SAME_QUEUE_ORDERED,
                                             mips,
                                             0,
                                             native,
                                             native_size,
                                             nullptr,
                                             nullptr};
        return weft_renderer_import_texture(renderer, &d, &out);
    }
} // namespace

int main() {
    try {
        // Prepare shared PNG & KTX2 page fixtures.
        const auto hero_png = weft::testing::encode_png(64, 64, make_hero_rgba());
        const auto bc1_png = weft::testing::encode_png(64, 64, make_bc1_opaque_rgba());
        const auto mask_png = weft::testing::encode_png(64, 64, make_mask_rgba());
        const auto border_png = weft::testing::encode_png(48, 48, make_border_rgba());
        const auto red_png = weft::testing::encode_png(64, 64, solid_rgba(64, 64, {230, 30, 30, 255}));

        const auto hero_bc7 = cook_png_to(hero_png, weft::paint::GpuFormat::Bc7Unorm);
        const auto hero_bc3 = cook_png_to(hero_png, weft::paint::GpuFormat::Bc3Unorm);
        const auto opaque_bc1 = cook_png_to(bc1_png, weft::paint::GpuFormat::Bc1Unorm);
        const auto mask_bc7 = cook_png_to(mask_png, weft::paint::GpuFormat::Bc7Unorm);
        const auto border_bc7 = cook_png_to(border_png, weft::paint::GpuFormat::Bc7Unorm);
        const auto mip_bc7 = make_distinct_mip_bc7_ktx2();
        const auto astc_ktx2 = cook_png_to(hero_png, weft::paint::GpuFormat::Astc4x4Unorm);

        const std::map<std::string, std::vector<std::uint8_t>> png_files{
            {"hero.png", hero_png}, {"hero3.png", hero_png},   {"opaque.png", bc1_png},
            {"mask.png", mask_png}, {"border.png", border_png}, {"mip.png", red_png},
        };
        // Exact same HTML/CSS URLs (.png), served as KTX2 bytes via magic-byte sniffing!
        const std::map<std::string, std::vector<std::uint8_t>> ktx2_files{
            {"hero.png", hero_bc7}, {"hero3.png", hero_bc3},   {"opaque.png", opaque_bc1},
            {"mask.png", mask_bc7}, {"border.png", border_bc7}, {"mip.png", mip_bc7},
        };
        const std::map<std::string, std::vector<std::uint8_t>> astc_files{{"hero.png", astc_ktx2}};

        weft_runtime* runtime{};
        ok(weft_runtime_create(nullptr, &runtime), "runtime");
        struct RuntimeGuard {
            weft_runtime* r;
            ~RuntimeGuard() {
                if (r) {
                    weft_runtime_destroy(r);
                }
            }
        } runtime_guard{runtime};

        Page png_page(runtime, page_images_script, page_images_css, png_files);
        Page ktx2_page(runtime, page_images_script, page_images_css, ktx2_files);
        Page astc_page(runtime,
                       "const i=document.createElement('img');i.src='hero.png';i.style.width='64px';i.style.height='64px';"
                       "document.getElementById('root').appendChild(i);",
                       "#root{position:relative;width:100%;height:100%}", astc_files);
        Page ext_page(runtime, external_bc_script, external_bc_css, {});

        auto* png_frame = png_page.frame();
        auto* ktx2_frame = ktx2_page.frame();
        auto* astc_frame = astc_page.frame();
        auto* ext_frame = ext_page.frame();

        const auto ext_srgb_mips = make_external_bc7_mips();
        auto ext_lin_lvl0 = weft::cook::encode_gpu_level(
            weft::paint::GpuFormat::Bc7Unorm, 16u, 16u, solid_rgba(16, 16, {0, 255, 0, 255}),
            weft::cook::EncodeOptions{weft::cook::QualityPreset::Fast, 0.0f, 1u});
        require(ext_lin_lvl0.has_value(), "encode external linear BC7");
        const std::vector<std::vector<std::uint8_t>> ext_lin_mips{*ext_lin_lvl0};

        // ---- 1. D3D11 (WARP) ----
        {
            D3D11Harness d3d11;
            Pixels png_px, ktx2_px, dummy_px;
            {
                const auto p_png = prepare_scene(d3d11.renderer, png_frame);
                ok(d3d11.draw_into(p_png, png_px), "D3D11 PNG draw");
                ok(weft_renderer_release_prepared(d3d11.renderer, p_png), "release");
            }
            {
                const auto p_ktx2 = prepare_scene(d3d11.renderer, ktx2_frame);
                ok(d3d11.draw_into(p_ktx2, ktx2_px), "D3D11 KTX2 draw");
                ok(weft_renderer_release_prepared(d3d11.renderer, p_ktx2), "release");
            }
            verify_page_ktx2_pixels(ktx2_px, png_px, "D3D11");

            // ASTC 4x4 on D3D11 must fail cleanly with UNSUPPORTED_FEATURE.
            {
                const auto p_astc = prepare_scene(d3d11.renderer, astc_frame);
                require(d3d11.draw_into(p_astc, dummy_px) == WEFT_RENDER_UNSUPPORTED_FEATURE,
                        "D3D11 rejects ASTC page image with UNSUPPORTED_FEATURE");
                require(!last_failure_of(d3d11.renderer).empty(), "D3D11 populates last_failure for ASTC");
                ok(weft_renderer_release_prepared(d3d11.renderer, p_astc), "release");
            }

            // External BC7 linear & sRGB with mipmaps on D3D11.
            for (const auto f : {WEFT_RENDER_TARGET_LINEAR_BC1, WEFT_RENDER_TARGET_SRGB_BC1,
                                 WEFT_RENDER_TARGET_LINEAR_BC3, WEFT_RENDER_TARGET_SRGB_BC3,
                                 WEFT_RENDER_TARGET_LINEAR_BC7, WEFT_RENDER_TARGET_SRGB_BC7}) {
                require((d3d11.external.formats & (1u << f)) != 0u, "D3D11 external advertises BC formats");
            }
            const auto srv_lin = d3d11.make_bc7_srv(DXGI_FORMAT_BC7_UNORM, 16, 16, ext_lin_mips);
            const auto srv_srgb = d3d11.make_bc7_srv(DXGI_FORMAT_BC7_UNORM_SRGB, 16, 16, ext_srgb_mips);
            const weft_render_d3d11_texture n_lin{sizeof(n_lin), WEFT_RENDER_EXTERNAL_ABI_VERSION, srv_lin.Get(), 0};
            const weft_render_d3d11_texture n_srgb{sizeof(n_srgb), WEFT_RENDER_EXTERNAL_ABI_VERSION, srv_srgb.Get(), 0};
            weft_render_handle h_lin{}, h_srgb{};
            ok(import_external(d3d11.renderer, &n_lin, sizeof(n_lin), 16, 16, 1, WEFT_RENDER_TARGET_LINEAR_BC7, 1,
                               h_lin),
               "D3D11 import linear BC7");
            ok(import_external(d3d11.renderer, &n_srgb, sizeof(n_srgb), 16, 16, 5, WEFT_RENDER_TARGET_SRGB_BC7, 2,
                               h_srgb),
               "D3D11 import sRGB BC7");
            const auto p_ext =
                prepare_scene(d3d11.renderer, ext_frame, {bind_tex("ext_lin", h_lin), bind_tex("ext_srgb", h_srgb)});
            Pixels ext_px;
            ok(d3d11.draw_into(p_ext, ext_px), "D3D11 external BC7 draw");
            verify_external_bc_pixels(ext_px, "D3D11");
            ok(weft_renderer_release_prepared(d3d11.renderer, p_ext), "release");
            ok(weft_renderer_release_texture(d3d11.renderer, h_lin), "release");
            ok(weft_renderer_release_texture(d3d11.renderer, h_srgb), "release");
            std::cout << "  D3D11 (WARP): KTX2 page + mipmaps + ASTC refusal + external BC7 PASS\n";
        }

        // ---- 2. D3D12 (WARP + debug layer) ----
        {
            D3D12Harness d3d12;
            require(d3d12.open(), "D3D12 WARP device");
            Pixels png_px, ktx2_px, dummy_px;
            {
                const auto p_png = prepare_scene(d3d12.renderer, png_frame);
                ok(d3d12.draw_into(p_png, png_px), "D3D12 PNG draw");
                ok(weft_renderer_release_prepared(d3d12.renderer, p_png), "release");
            }
            {
                const auto p_ktx2 = prepare_scene(d3d12.renderer, ktx2_frame);
                ok(d3d12.draw_into(p_ktx2, ktx2_px), "D3D12 KTX2 draw");
                ok(weft_renderer_release_prepared(d3d12.renderer, p_ktx2), "release");
            }
            verify_page_ktx2_pixels(ktx2_px, png_px, "D3D12");

            {
                const auto p_astc = prepare_scene(d3d12.renderer, astc_frame);
                require(d3d12.draw_into(p_astc, dummy_px) == WEFT_RENDER_UNSUPPORTED_FEATURE,
                        "D3D12 rejects ASTC page image with UNSUPPORTED_FEATURE");
                require(!last_failure_of(d3d12.renderer).empty(), "D3D12 populates last_failure for ASTC");
                ok(weft_renderer_release_prepared(d3d12.renderer, p_astc), "release");
            }

            // External BC7 linear & sRGB with mipmaps on D3D12.
            for (const auto f : {WEFT_RENDER_TARGET_LINEAR_BC1, WEFT_RENDER_TARGET_SRGB_BC1,
                                 WEFT_RENDER_TARGET_LINEAR_BC3, WEFT_RENDER_TARGET_SRGB_BC3,
                                 WEFT_RENDER_TARGET_LINEAR_BC7, WEFT_RENDER_TARGET_SRGB_BC7}) {
                require((d3d12.external.formats & (1u << f)) != 0u, "D3D12 external advertises BC formats");
            }
            const auto res_lin = d3d12.make_bc7_resource(DXGI_FORMAT_BC7_UNORM, 16, 16, ext_lin_mips);
            const auto res_srgb = d3d12.make_bc7_resource(DXGI_FORMAT_BC7_UNORM_SRGB, 16, 16, ext_srgb_mips);
            const weft_render_d3d12_texture n_lin{sizeof(n_lin), WEFT_RENDER_EXTERNAL_ABI_VERSION, res_lin.Get(), 0};
            const weft_render_d3d12_texture n_srgb{sizeof(n_srgb), WEFT_RENDER_EXTERNAL_ABI_VERSION, res_srgb.Get(), 0};
            weft_render_handle h_lin{}, h_srgb{};
            ok(import_external(d3d12.renderer, &n_lin, sizeof(n_lin), 16, 16, 1, WEFT_RENDER_TARGET_LINEAR_BC7, 1,
                               h_lin),
               "D3D12 import linear BC7");
            ok(import_external(d3d12.renderer, &n_srgb, sizeof(n_srgb), 16, 16, 5, WEFT_RENDER_TARGET_SRGB_BC7, 2,
                               h_srgb),
               "D3D12 import sRGB BC7");
            const auto p_ext =
                prepare_scene(d3d12.renderer, ext_frame, {bind_tex("ext_lin", h_lin), bind_tex("ext_srgb", h_srgb)});
            Pixels ext_px;
            ok(d3d12.draw_into(p_ext, ext_px), "D3D12 external BC7 draw");
            verify_external_bc_pixels(ext_px, "D3D12");
            ok(weft_renderer_release_prepared(d3d12.renderer, p_ext), "release");
            ok(weft_renderer_release_texture(d3d12.renderer, h_lin), "release");
            ok(weft_renderer_release_texture(d3d12.renderer, h_srgb), "release");
            d3d12.check_messages();
            std::cout << "  D3D12 (WARP + debug): KTX2 page + mipmaps + ASTC refusal + external BC7 PASS\n";
        }

        // ---- 3. Vulkan (machine device + validation) ----
#ifdef WEFT_TEST_VULKAN
        {
            VulkanHarness vk_gpu;
            if (vk_gpu.open()) {
                if (vk_gpu.device->bc_compression) {
                    const auto p_png = prepare_scene(vk_gpu.renderer, png_frame);
                    const auto p_ktx2 = prepare_scene(vk_gpu.renderer, ktx2_frame);
                    Pixels png_px, ktx2_px;
                    ok(vk_gpu.draw_into(p_png, png_px), "Vulkan PNG draw");
                    ok(vk_gpu.draw_into(p_ktx2, ktx2_px), "Vulkan KTX2 draw");
                    verify_page_ktx2_pixels(ktx2_px, png_px, "Vulkan");
                    ok(weft_renderer_release_prepared(vk_gpu.renderer, p_png), "release");
                    ok(weft_renderer_release_prepared(vk_gpu.renderer, p_ktx2), "release");

                    if (!vk_gpu.device->astc_ldr_compression) {
                        const auto p_astc = prepare_scene(vk_gpu.renderer, astc_frame);
                        Pixels dummy_px;
                        require(vk_gpu.draw_into(p_astc, dummy_px) == WEFT_RENDER_UNSUPPORTED_FEATURE,
                                "Vulkan rejects ASTC when device lacks textureCompressionASTC_LDR");
                        ok(weft_renderer_release_prepared(vk_gpu.renderer, p_astc), "release");
                    }

                    // External BC7 linear & sRGB with mipmaps on Vulkan.
                    if ((vk_gpu.external.formats & (1u << WEFT_RENDER_TARGET_SRGB_BC7)) != 0u) {
                        auto img_lin = vk_gpu.make_bc7_image(VK_FORMAT_BC7_UNORM_BLOCK, 16, 16, ext_lin_mips);
                        auto img_srgb = vk_gpu.make_bc7_image(VK_FORMAT_BC7_SRGB_BLOCK, 16, 16, ext_srgb_mips);
                        const weft_render_vulkan_texture n_lin{sizeof(n_lin), WEFT_RENDER_EXTERNAL_ABI_VERSION,
                                                               u64(vk_gpu.device->device), u64(img_lin.view),
                                                               u64(img_lin.image)};
                        const weft_render_vulkan_texture n_srgb{sizeof(n_srgb), WEFT_RENDER_EXTERNAL_ABI_VERSION,
                                                                u64(vk_gpu.device->device), u64(img_srgb.view),
                                                                u64(img_srgb.image)};
                        weft_render_handle h_lin{}, h_srgb{};
                        ok(import_external(vk_gpu.renderer, &n_lin, sizeof(n_lin), 16, 16, 1,
                                           WEFT_RENDER_TARGET_LINEAR_BC7, 1, h_lin),
                           "Vulkan import linear BC7");
                        ok(import_external(vk_gpu.renderer, &n_srgb, sizeof(n_srgb), 16, 16, 5,
                                           WEFT_RENDER_TARGET_SRGB_BC7, 2, h_srgb),
                           "Vulkan import sRGB BC7");
                        const auto p_ext = prepare_scene(vk_gpu.renderer, ext_frame,
                                                         {bind_tex("ext_lin", h_lin), bind_tex("ext_srgb", h_srgb)});
                        Pixels ext_px;
                        ok(vk_gpu.draw_into(p_ext, ext_px), "Vulkan external BC7 draw");
                        verify_external_bc_pixels(ext_px, "Vulkan");
                        ok(weft_renderer_release_prepared(vk_gpu.renderer, p_ext), "release");
                        ok(weft_renderer_release_texture(vk_gpu.renderer, h_lin), "release");
                        ok(weft_renderer_release_texture(vk_gpu.renderer, h_srgb), "release");
                        vk_gpu.device->destroy(img_lin);
                        vk_gpu.device->destroy(img_srgb);
                    }
                    std::cout << "  Vulkan: KTX2 page + mipmaps + external BC7 PASS\n";
                } else {
                    std::cout << "  Vulkan device does not advertise textureCompressionBC; skipped BC assertions\n";
                }
            }
        }
#endif

        weft_view_frame_release(png_frame);
        weft_view_frame_release(ktx2_frame);
        weft_view_frame_release(astc_frame);
        weft_view_frame_release(ext_frame);

        std::cout << "PASS render gpu texture contract\n";
        return 0;
    } catch (const std::exception& e) {
        std::cerr << "FAIL: " << e.what() << '\n';
        return 1;
    }
}
