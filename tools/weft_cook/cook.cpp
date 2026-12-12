#include "cook.hpp"

#include "scene/scene_native.hpp"
#include "view/view_image_ktx2.hpp"
#include "view/view_images.hpp"

#include "astcenc.h"
// rdo_bc_encoder.h includes bc7enc.h (which lacks include guards), bc7decomp.h and rgbcx.h.
#include "rdo_bc_encoder.h"

#include <algorithm>
#include <array>
#include <atomic>
#include <cctype>
#include <cmath>
#include <cstdio>
#include <cstring>
#include <fstream>
#include <iomanip>
#include <limits>
#include <map>
#include <mutex>
#include <sstream>
#include <string>
#include <thread>
#include <variant>
#include <vector>

namespace weft::cook {
    namespace {
        std::string to_lower_ascii(std::string_view text) {
            std::string out;
            out.reserve(text.size());
            for (const unsigned char ch : text) {
                out.push_back(static_cast<char>(std::tolower(ch)));
            }
            return out;
        }

        std::string normalize_slashes(std::string_view text) {
            std::string out(text);
            for (char& ch : out) {
                if (ch == '\\') {
                    ch = '/';
                }
            }
            return out;
        }

        bool is_supported_source_extension(const std::filesystem::path& path) {
            const auto ext = to_lower_ascii(path.extension().string());
            return ext == ".png" || ext == ".jpg" || ext == ".jpeg" || ext == ".webp";
        }

        std::uint32_t resolve_thread_count(std::uint32_t requested) {
            if (requested > 0) {
                return requested;
            }
            const auto hw = std::thread::hardware_concurrency();
            return hw > 0 ? hw : 1u;
        }

        // Protects global encoder init (rgbcx::init / bc7enc_compress_block_init) and rdo_bc_encoder::init() which
        // re-invokes rgbcx::init().
        std::mutex& bc_global_mutex() {
            static std::mutex mutex;
            return mutex;
        }

        void ensure_bc_encoders_initialized() {
            static std::once_flag once;
            std::call_once(once, []() {
                std::lock_guard<std::mutex> lock(bc_global_mutex());
                rgbcx::init(rgbcx::bc1_approx_mode::cBC1Ideal);
                bc7enc_compress_block_init();
            });
        }

        void extract_block_4x4_clamped(std::span<const std::uint8_t> rgba, std::uint32_t width, std::uint32_t height,
                                       std::uint32_t bx, std::uint32_t by, std::uint8_t dst[64]) noexcept {
            for (std::uint32_t dy = 0; dy < 4u; ++dy) {
                const std::uint32_t sy = std::min(by * 4u + dy, height - 1u);
                for (std::uint32_t dx = 0; dx < 4u; ++dx) {
                    const std::uint32_t sx = std::min(bx * 4u + dx, width - 1u);
                    const std::size_t src_off = (std::size_t(sy) * width + sx) * 4u;
                    const std::size_t dst_off = (std::size_t(dy) * 4u + dx) * 4u;
                    dst[dst_off + 0] = rgba[src_off + 0];
                    dst[dst_off + 1] = rgba[src_off + 1];
                    dst[dst_off + 2] = rgba[src_off + 2];
                    dst[dst_off + 3] = rgba[src_off + 3];
                }
            }
        }

        Result<std::vector<std::uint8_t>> encode_bc_rdo(paint::GpuFormat format, std::uint32_t width,
                                                        std::uint32_t height,
                                                        std::span<const std::uint8_t> premul_rgba,
                                                        const EncodeOptions& options) {
            utils::image_u8 src(width, height);
            auto& pixels = src.get_pixels();
            const std::size_t count = std::size_t(width) * height;
            for (std::size_t i = 0; i < count; ++i) {
                const std::size_t off = i * 4u;
                pixels[i].set(premul_rgba[off + 0], premul_rgba[off + 1], premul_rgba[off + 2], premul_rgba[off + 3]);
            }

            rdo_bc::rdo_bc_params params;
            params.m_perceptual = false;
            params.m_y_flip = false;
            params.m_rdo_lambda = options.rdo_lambda;
            params.m_rdo_debug_output = false;
            params.m_status_output = false;
            // CRITICAL for BC1_RGBA_UNORM: never emit 3-color mode, where selector 3 decodes as alpha=0.
            params.m_use_bc1_3color_mode = false;
            params.m_use_bc1_3color_mode_for_black = false;
            params.m_bc1_mode = rgbcx::bc1_approx_mode::cBC1Ideal;

            const auto threads = resolve_thread_count(options.threads);
            params.m_rdo_multithreading = threads > 1u;
            params.m_rdo_max_threads = threads;

            switch (format) {
                case paint::GpuFormat::Bc1Unorm:
                    params.m_dxgi_format = DXGI_FORMAT_BC1_UNORM;
                    break;
                case paint::GpuFormat::Bc3Unorm:
                    params.m_dxgi_format = DXGI_FORMAT_BC3_UNORM;
                    break;
                case paint::GpuFormat::Bc7Unorm:
                    params.m_dxgi_format = DXGI_FORMAT_BC7_UNORM;
                    params.m_bc7enc_reduce_entropy = true;
                    break;
                default:
                    return make_diagnostic(Diag::SceneProfile, "unsupported BC format for RDO encoder");
            }

            switch (options.quality) {
                case QualityPreset::Fast:
                    params.m_bc7_uber_level = 0;
                    params.m_bc7enc_max_partitions_to_scan = 16;
                    params.m_bc1_quality_level = 8;
                    params.m_use_hq_bc345 = false;
                    break;
                case QualityPreset::Balanced:
                    params.m_bc7_uber_level = 1;
                    params.m_bc7enc_max_partitions_to_scan = 32;
                    params.m_bc1_quality_level = 14;
                    params.m_use_hq_bc345 = true;
                    params.m_bc345_search_rad = 3;
                    break;
                case QualityPreset::High:
                    params.m_bc7_uber_level = BC7ENC_MAX_UBER_LEVEL;
                    params.m_bc7enc_max_partitions_to_scan = BC7ENC_MAX_PARTITIONS;
                    params.m_bc1_quality_level = static_cast<int>(rgbcx::MAX_LEVEL);
                    params.m_use_hq_bc345 = true;
                    params.m_bc345_search_rad = 5;
                    break;
            }

            std::lock_guard<std::mutex> lock(bc_global_mutex());
            rdo_bc::rdo_bc_encoder encoder;
            if (!encoder.init(src, params)) {
                return make_diagnostic(Diag::SceneProfile, "rdo_bc_encoder::init failed");
            }
            if (!encoder.encode()) {
                return make_diagnostic(Diag::SceneProfile, "rdo_bc_encoder::encode failed");
            }

            const std::size_t expected = paint::gpu_format_level_bytes(format, width, height);
            const std::size_t produced = encoder.get_total_blocks_size_in_bytes();
            if (!expected || produced != expected) {
                return make_diagnostic(Diag::SceneProfile, "rdo_bc_encoder produced unexpected block byte size");
            }

            std::vector<std::uint8_t> out(produced);
            std::memcpy(out.data(), encoder.get_blocks(), produced);
            return out;
        }

        Result<std::vector<std::uint8_t>> encode_bc_direct(paint::GpuFormat format, std::uint32_t width,
                                                           std::uint32_t height,
                                                           std::span<const std::uint8_t> premul_rgba,
                                                           const EncodeOptions& options) {
            ensure_bc_encoders_initialized();
            const auto info = paint::gpu_format_info(format);
            const std::uint32_t blocks_x = paint::gpu_format_blocks(width, 4u);
            const std::uint32_t blocks_y = paint::gpu_format_blocks(height, 4u);
            const std::size_t total_blocks = std::size_t(blocks_x) * blocks_y;
            const std::size_t total_bytes = paint::gpu_format_level_bytes(format, width, height);
            if (!total_bytes) {
                return make_diagnostic(Diag::SceneProfile, "invalid BC mip level dimensions");
            }

            bc7enc_compress_block_params bc7_params{};
            bc7enc_compress_block_params_init(&bc7_params);
            bc7enc_compress_block_params_init_linear_weights(&bc7_params);
            std::uint32_t bc1_level = 14u;
            bool bc3_hq = true;
            std::uint32_t bc3_search_rad = 3u;
            switch (options.quality) {
                case QualityPreset::Fast:
                    bc7_params.m_uber_level = 0;
                    bc7_params.m_max_partitions = 16;
                    bc1_level = 8u;
                    bc3_hq = false;
                    break;
                case QualityPreset::Balanced:
                    bc7_params.m_uber_level = 1;
                    bc7_params.m_max_partitions = 32;
                    bc1_level = 14u;
                    bc3_hq = true;
                    bc3_search_rad = 3u;
                    break;
                case QualityPreset::High:
                    bc7_params.m_uber_level = BC7ENC_MAX_UBER_LEVEL;
                    bc7_params.m_max_partitions = BC7ENC_MAX_PARTITIONS;
                    bc1_level = rgbcx::MAX_LEVEL;
                    bc3_hq = true;
                    bc3_search_rad = 5u;
                    break;
            }

            std::vector<std::uint8_t> out(total_bytes);
            auto encode_range = [&](std::size_t begin_block, std::size_t end_block) {
                std::uint8_t block_pixels[64];
                for (std::size_t idx = begin_block; idx < end_block; ++idx) {
                    const std::uint32_t bx = static_cast<std::uint32_t>(idx % blocks_x);
                    const std::uint32_t by = static_cast<std::uint32_t>(idx / blocks_x);
                    extract_block_4x4_clamped(premul_rgba, width, height, bx, by, block_pixels);
                    std::uint8_t* dst = out.data() + idx * info.block_bytes;
                    switch (format) {
                        case paint::GpuFormat::Bc1Unorm:
                            // CRITICAL: allow_3color=false, use_transparent_texels_for_black=false so BC1_RGBA_UNORM
                            // never decodes dark pixels with alpha=0.
                            rgbcx::encode_bc1(bc1_level, dst, block_pixels, false, false);
                            break;
                        case paint::GpuFormat::Bc3Unorm:
                            if (bc3_hq) {
                                rgbcx::encode_bc3_hq(bc1_level, dst, block_pixels, bc3_search_rad,
                                                     rgbcx::BC4_USE_ALL_MODES);
                            } else {
                                rgbcx::encode_bc3(bc1_level, dst, block_pixels);
                            }
                            break;
                        case paint::GpuFormat::Bc7Unorm:
                            bc7enc_compress_block(dst, block_pixels, &bc7_params);
                            break;
                        default:
                            break;
                    }
                }
            };

            const std::uint32_t threads = resolve_thread_count(options.threads);
            if (threads <= 1u || total_blocks < 128u) {
                encode_range(0, total_blocks);
            } else {
                const std::uint32_t workers =
                    static_cast<std::uint32_t>(std::min<std::size_t>(threads, total_blocks / 32u));
                if (workers <= 1u) {
                    encode_range(0, total_blocks);
                } else {
                    std::vector<std::thread> pool;
                    pool.reserve(workers - 1u);
                    const std::size_t chunk = (total_blocks + workers - 1u) / workers;
                    for (std::uint32_t w = 1u; w < workers; ++w) {
                        const std::size_t b = std::min(total_blocks, std::size_t(w) * chunk);
                        const std::size_t e = std::min(total_blocks, b + chunk);
                        pool.emplace_back(encode_range, b, e);
                    }
                    encode_range(0, std::min(total_blocks, chunk));
                    for (auto& t : pool) {
                        t.join();
                    }
                }
            }
            return out;
        }

        Result<std::vector<std::uint8_t>> encode_astc(paint::GpuFormat format, std::uint32_t width,
                                                      std::uint32_t height,
                                                      std::span<const std::uint8_t> premul_rgba,
                                                      const EncodeOptions& options) {
            const auto info = paint::gpu_format_info(format);
            const std::size_t total_bytes = paint::gpu_format_level_bytes(format, width, height);
            if (!info.is_astc || !total_bytes) {
                return make_diagnostic(Diag::SceneProfile, "invalid ASTC format or dimensions");
            }

            float astc_quality = ASTCENC_PRE_MEDIUM;
            switch (options.quality) {
                case QualityPreset::Fast:
                    astc_quality = ASTCENC_PRE_FAST;
                    break;
                case QualityPreset::Balanced:
                    astc_quality = ASTCENC_PRE_MEDIUM;
                    break;
                case QualityPreset::High:
                    astc_quality = ASTCENC_PRE_THOROUGH;
                    break;
            }

            astcenc_config config{};
            // Page images are encoded sRGB premultiplied UNORM (sampled without hardware sRGB decode), so ASTCENC_PRF_LDR.
            const astcenc_error cfg_err =
                astcenc_config_init(ASTCENC_PRF_LDR, info.block_width, info.block_height, 1u, astc_quality, 0u, &config);
            if (cfg_err != ASTCENC_SUCCESS) {
                return make_diagnostic(Diag::SceneProfile,
                                       std::string("astcenc_config_init failed: ") + astcenc_get_error_string(cfg_err));
            }

            const std::size_t blocks = total_bytes / 16u;
            const std::uint32_t requested = resolve_thread_count(options.threads);
            const std::uint32_t workers =
                (blocks >= 256u && requested > 1u)
                    ? static_cast<std::uint32_t>(std::min<std::size_t>(requested, blocks / 64u))
                    : 1u;

            astcenc_context* ctx = nullptr;
            const astcenc_error alloc_err = astcenc_context_alloc(&config, workers, &ctx, nullptr);
            if (alloc_err != ASTCENC_SUCCESS || !ctx) {
                return make_diagnostic(Diag::SceneProfile, std::string("astcenc_context_alloc failed: ") +
                                                               astcenc_get_error_string(alloc_err));
            }

            struct CtxGuard {
                astcenc_context* ptr;
                ~CtxGuard() {
                    if (ptr) {
                        astcenc_context_free(ptr);
                    }
                }
            } guard{ctx};

            std::vector<std::uint8_t> mutable_copy(premul_rgba.begin(), premul_rgba.end());
            void* slices[1] = {mutable_copy.data()};
            astcenc_image image{};
            image.dim_x = width;
            image.dim_y = height;
            image.dim_z = 1u;
            image.data_type = ASTCENC_TYPE_U8;
            image.data = slices;

            const astcenc_swizzle swizzle{ASTCENC_SWZ_R, ASTCENC_SWZ_G, ASTCENC_SWZ_B, ASTCENC_SWZ_A};
            std::vector<std::uint8_t> out(total_bytes);

            std::atomic<astcenc_error> first_error{ASTCENC_SUCCESS};
            auto run_worker = [&](std::uint32_t tid) {
                const astcenc_error err = astcenc_compress_image(ctx, &image, &swizzle, out.data(), out.size(), tid);
                if (err != ASTCENC_SUCCESS) {
                    astcenc_error expected = ASTCENC_SUCCESS;
                    first_error.compare_exchange_strong(expected, err);
                }
            };

            if (workers == 1u) {
                run_worker(0u);
            } else {
                std::vector<std::thread> pool;
                pool.reserve(workers - 1u);
                for (std::uint32_t tid = 1u; tid < workers; ++tid) {
                    pool.emplace_back(run_worker, tid);
                }
                run_worker(0u);
                for (auto& t : pool) {
                    t.join();
                }
            }

            if (const astcenc_error err = first_error.load(); err != ASTCENC_SUCCESS) {
                return make_diagnostic(Diag::SceneProfile, std::string("astcenc_compress_image failed: ") +
                                                               astcenc_get_error_string(err));
            }
            return out;
        }

        // Pure C++ SHA-256 (FIPS 180-4) for incremental texture cache keys.
        struct Sha256 {
            std::array<std::uint32_t, 8> state{0x6a09e667u, 0xbb67ae85u, 0x3c6ef372u, 0xa54ff53au,
                                               0x510e527fu, 0x9b05688cu, 0x1f83d9abu, 0x5be0cd19u};
            std::array<std::uint8_t, 64> buf{};
            std::size_t buf_len{};
            std::uint64_t bit_len{};

            static constexpr std::uint32_t rotr(std::uint32_t x, std::uint32_t n) noexcept {
                return (x >> n) | (x << (32u - n));
            }

            void transform(const std::uint8_t block[64]) noexcept {
                static constexpr std::array<std::uint32_t, 64> k{
                    0x428a2f98u, 0x71374491u, 0xb5c0fbcfu, 0xe9b5dba5u, 0x3956c25bu, 0x59f111f1u, 0x923f82a4u,
                    0xab1c5ed5u, 0xd807aa98u, 0x12835b01u, 0x243185beu, 0x550c7dc3u, 0x72be5d74u, 0x80deb1feu,
                    0x9bdc06a7u, 0xc19bf174u, 0xe49b69c1u, 0xefbe4786u, 0x0fc19dc6u, 0x240ca1ccu, 0x2de92c6fu,
                    0x4a7484aau, 0x5cb0a9dcu, 0x76f988dau, 0x983e5152u, 0xa831c66du, 0xb00327c8u, 0xbf597fc7u,
                    0xc6e00bf3u, 0xd5a79147u, 0x06ca6351u, 0x14292967u, 0x27b70a85u, 0x2e1b2138u, 0x4d2c6dfcu,
                    0x53380d13u, 0x650a7354u, 0x766a0abbu, 0x81c2c92eu, 0x92722c85u, 0xa2bfe8a1u, 0xa81a664bu,
                    0xc24b8b70u, 0xc76c51a3u, 0xd192e819u, 0xd6990624u, 0xf40e3585u, 0x106aa070u, 0x19a4c116u,
                    0x1e376c08u, 0x2748774cu, 0x34b0bcb5u, 0x391c0cb3u, 0x4ed8aa4au, 0x5b9cca4fu, 0x682e6ff3u,
                    0x748f82eeu, 0x78a5636fu, 0x84c87814u, 0x8cc70208u, 0x90befffau, 0xa4506cebu, 0xbef9a3f7u,
                    0xc67178f2u};

                std::uint32_t w[64]{};
                for (int i = 0; i < 16; ++i) {
                    w[i] = (std::uint32_t(block[i * 4 + 0]) << 24) | (std::uint32_t(block[i * 4 + 1]) << 16) |
                           (std::uint32_t(block[i * 4 + 2]) << 8) | std::uint32_t(block[i * 4 + 3]);
                }
                for (int i = 16; i < 64; ++i) {
                    const std::uint32_t s0 = rotr(w[i - 15], 7u) ^ rotr(w[i - 15], 18u) ^ (w[i - 15] >> 3u);
                    const std::uint32_t s1 = rotr(w[i - 2], 17u) ^ rotr(w[i - 2], 19u) ^ (w[i - 2] >> 10u);
                    w[i] = w[i - 16] + s0 + w[i - 7] + s1;
                }

                std::uint32_t a = state[0];
                std::uint32_t b = state[1];
                std::uint32_t c = state[2];
                std::uint32_t d = state[3];
                std::uint32_t e = state[4];
                std::uint32_t f = state[5];
                std::uint32_t g = state[6];
                std::uint32_t h = state[7];

                for (int i = 0; i < 64; ++i) {
                    const std::uint32_t s1 = rotr(e, 6u) ^ rotr(e, 11u) ^ rotr(e, 25u);
                    const std::uint32_t ch = (e & f) ^ ((~e) & g);
                    const std::uint32_t temp1 = h + s1 + ch + k[i] + w[i];
                    const std::uint32_t s0 = rotr(a, 2u) ^ rotr(a, 13u) ^ rotr(a, 22u);
                    const std::uint32_t maj = (a & b) ^ (a & c) ^ (b & c);
                    const std::uint32_t temp2 = s0 + maj;

                    h = g;
                    g = f;
                    f = e;
                    e = d + temp1;
                    d = c;
                    c = b;
                    b = a;
                    a = temp1 + temp2;
                }

                state[0] += a;
                state[1] += b;
                state[2] += c;
                state[3] += d;
                state[4] += e;
                state[5] += f;
                state[6] += g;
                state[7] += h;
            }

            void update(std::span<const std::uint8_t> data) noexcept {
                for (const std::uint8_t byte : data) {
                    buf[buf_len++] = byte;
                    if (buf_len == 64u) {
                        transform(buf.data());
                        bit_len += 512u;
                        buf_len = 0u;
                    }
                }
            }

            std::string finish_hex() {
                bit_len += std::uint64_t(buf_len) * 8u;
                buf[buf_len++] = 0x80u;
                if (buf_len > 56u) {
                    while (buf_len < 64u) {
                        buf[buf_len++] = 0u;
                    }
                    transform(buf.data());
                    buf_len = 0u;
                }
                while (buf_len < 56u) {
                    buf[buf_len++] = 0u;
                }
                for (int i = 7; i >= 0; --i) {
                    buf[buf_len++] = static_cast<std::uint8_t>((bit_len >> (i * 8)) & 0xffu);
                }
                transform(buf.data());

                static constexpr char hex[] = "0123456789abcdef";
                std::string out;
                out.reserve(64);
                for (const std::uint32_t word : state) {
                    for (int shift = 28; shift >= 0; shift -= 4) {
                        out.push_back(hex[(word >> shift) & 0xfu]);
                    }
                }
                return out;
            }
        };

        // Lightweight recursive-descent JSON value/parser for --rules.
        struct JsonValue {
            using Array = std::vector<JsonValue>;
            using Object = std::map<std::string, JsonValue, std::less<>>;
            std::variant<std::nullptr_t, bool, double, std::string, Array, Object> data{nullptr};

            bool is_object() const noexcept {
                return std::holds_alternative<Object>(data);
            }
            bool is_array() const noexcept {
                return std::holds_alternative<Array>(data);
            }
            bool is_string() const noexcept {
                return std::holds_alternative<std::string>(data);
            }
            bool is_number() const noexcept {
                return std::holds_alternative<double>(data);
            }
            bool is_bool() const noexcept {
                return std::holds_alternative<bool>(data);
            }
        };

        class JsonParser {
        public:
            explicit JsonParser(std::string_view input) : input_(input) {
            }

            Result<JsonValue> parse() {
                skip_ws();
                auto val = parse_value();
                if (!val) {
                    return val.error();
                }
                skip_ws();
                if (pos_ != input_.size()) {
                    return error("unexpected trailing characters");
                }
                return val;
            }

        private:
            std::string_view input_;
            std::size_t pos_{0};

            Diagnostic error(std::string_view msg) const {
                return make_diagnostic(Diag::SceneProfile,
                                       "rules JSON at byte " + std::to_string(pos_) + ": " + std::string(msg));
            }

            void skip_ws() {
                while (pos_ < input_.size()) {
                    const char ch = input_[pos_];
                    if (ch == ' ' || ch == '\t' || ch == '\r' || ch == '\n') {
                        ++pos_;
                    } else {
                        break;
                    }
                }
            }

            Result<JsonValue> parse_value() {
                skip_ws();
                if (pos_ >= input_.size()) {
                    return error("unexpected end of JSON");
                }
                const char ch = input_[pos_];
                if (ch == '{') {
                    return parse_object();
                }
                if (ch == '[') {
                    return parse_array();
                }
                if (ch == '"') {
                    auto str = parse_string();
                    if (!str) {
                        return str.error();
                    }
                    return JsonValue{std::move(*str)};
                }
                if (ch == 't') {
                    if (input_.substr(pos_, 4) == "true") {
                        pos_ += 4;
                        return JsonValue{true};
                    }
                    return error("invalid token");
                }
                if (ch == 'f') {
                    if (input_.substr(pos_, 5) == "false") {
                        pos_ += 5;
                        return JsonValue{false};
                    }
                    return error("invalid token");
                }
                if (ch == 'n') {
                    if (input_.substr(pos_, 4) == "null") {
                        pos_ += 4;
                        return JsonValue{nullptr};
                    }
                    return error("invalid token");
                }
                if (ch == '-' || (ch >= '0' && ch <= '9')) {
                    return parse_number();
                }
                return error("unexpected character");
            }

            Result<std::string> parse_string() {
                if (pos_ >= input_.size() || input_[pos_] != '"') {
                    return error("expected '\"'");
                }
                ++pos_;
                std::string out;
                while (pos_ < input_.size()) {
                    const char ch = input_[pos_++];
                    if (ch == '"') {
                        return out;
                    }
                    if (static_cast<unsigned char>(ch) < 0x20u) {
                        return error("unescaped control character in string");
                    }
                    if (ch == '\\') {
                        if (pos_ >= input_.size()) {
                            return error("unterminated escape sequence");
                        }
                        const char esc = input_[pos_++];
                        switch (esc) {
                            case '"':
                            case '\\':
                            case '/':
                                out.push_back(esc);
                                break;
                            case 'b':
                                out.push_back('\b');
                                break;
                            case 'f':
                                out.push_back('\f');
                                break;
                            case 'n':
                                out.push_back('\n');
                                break;
                            case 'r':
                                out.push_back('\r');
                                break;
                            case 't':
                                out.push_back('\t');
                                break;
                            case 'u': {
                                if (pos_ + 4 > input_.size()) {
                                    return error("incomplete \\u escape");
                                }
                                unsigned code = 0;
                                for (int i = 0; i < 4; ++i) {
                                    const char h = input_[pos_++];
                                    code <<= 4;
                                    if (h >= '0' && h <= '9') {
                                        code |= static_cast<unsigned>(h - '0');
                                    } else if (h >= 'a' && h <= 'f') {
                                        code |= static_cast<unsigned>(h - 'a' + 10);
                                    } else if (h >= 'A' && h <= 'F') {
                                        code |= static_cast<unsigned>(h - 'A' + 10);
                                    } else {
                                        return error("invalid hex digit in \\u escape");
                                    }
                                }
                                if (code < 0x80u) {
                                    out.push_back(static_cast<char>(code));
                                } else if (code < 0x800u) {
                                    out.push_back(static_cast<char>(0xc0u | (code >> 6)));
                                    out.push_back(static_cast<char>(0x80u | (code & 0x3fu)));
                                } else {
                                    out.push_back(static_cast<char>(0xe0u | (code >> 12)));
                                    out.push_back(static_cast<char>(0x80u | ((code >> 6) & 0x3fu)));
                                    out.push_back(static_cast<char>(0x80u | (code & 0x3fu)));
                                }
                                break;
                            }
                            default:
                                return error("unknown escape sequence");
                        }
                    } else {
                        out.push_back(ch);
                    }
                }
                return error("unterminated string");
            }

            Result<JsonValue> parse_number() {
                const std::size_t start = pos_;
                if (pos_ < input_.size() && input_[pos_] == '-') {
                    ++pos_;
                }
                if (pos_ >= input_.size() || !std::isdigit(static_cast<unsigned char>(input_[pos_]))) {
                    return error("invalid number");
                }
                if (input_[pos_] == '0') {
                    ++pos_;
                } else {
                    while (pos_ < input_.size() && std::isdigit(static_cast<unsigned char>(input_[pos_]))) {
                        ++pos_;
                    }
                }
                if (pos_ < input_.size() && input_[pos_] == '.') {
                    ++pos_;
                    if (pos_ >= input_.size() || !std::isdigit(static_cast<unsigned char>(input_[pos_]))) {
                        return error("invalid fractional number");
                    }
                    while (pos_ < input_.size() && std::isdigit(static_cast<unsigned char>(input_[pos_]))) {
                        ++pos_;
                    }
                }
                if (pos_ < input_.size() && (input_[pos_] == 'e' || input_[pos_] == 'E')) {
                    ++pos_;
                    if (pos_ < input_.size() && (input_[pos_] == '+' || input_[pos_] == '-')) {
                        ++pos_;
                    }
                    if (pos_ >= input_.size() || !std::isdigit(static_cast<unsigned char>(input_[pos_]))) {
                        return error("invalid exponent");
                    }
                    while (pos_ < input_.size() && std::isdigit(static_cast<unsigned char>(input_[pos_]))) {
                        ++pos_;
                    }
                }
                const std::string text(input_.substr(start, pos_ - start));
                try {
                    std::size_t consumed = 0;
                    const double val = std::stod(text, &consumed);
                    if (consumed != text.size() || !std::isfinite(val)) {
                        return error("number out of range");
                    }
                    return JsonValue{val};
                } catch (...) {
                    return error("number out of range");
                }
            }

            Result<JsonValue> parse_array() {
                ++pos_; // '['
                JsonValue::Array arr;
                skip_ws();
                if (pos_ < input_.size() && input_[pos_] == ']') {
                    ++pos_;
                    return JsonValue{std::move(arr)};
                }
                while (true) {
                    auto elem = parse_value();
                    if (!elem) {
                        return elem.error();
                    }
                    arr.push_back(std::move(*elem));
                    skip_ws();
                    if (pos_ >= input_.size()) {
                        return error("unterminated array");
                    }
                    if (input_[pos_] == ']') {
                        ++pos_;
                        return JsonValue{std::move(arr)};
                    }
                    if (input_[pos_] != ',') {
                        return error("expected ',' or ']' in array");
                    }
                    ++pos_;
                }
            }

            Result<JsonValue> parse_object() {
                ++pos_; // '{'
                JsonValue::Object obj;
                skip_ws();
                if (pos_ < input_.size() && input_[pos_] == '}') {
                    ++pos_;
                    return JsonValue{std::move(obj)};
                }
                while (true) {
                    skip_ws();
                    auto key = parse_string();
                    if (!key) {
                        return key.error();
                    }
                    skip_ws();
                    if (pos_ >= input_.size() || input_[pos_] != ':') {
                        return error("expected ':' after object key");
                    }
                    ++pos_;
                    auto val = parse_value();
                    if (!val) {
                        return val.error();
                    }
                    obj.insert_or_assign(std::move(*key), std::move(*val));
                    skip_ws();
                    if (pos_ >= input_.size()) {
                        return error("unterminated object");
                    }
                    if (input_[pos_] == '}') {
                        ++pos_;
                        return JsonValue{std::move(obj)};
                    }
                    if (input_[pos_] != ',') {
                        return error("expected ',' or '}' in object");
                    }
                    ++pos_;
                }
            }
        };

        std::string json_escape(std::string_view text) {
            std::string out;
            out.reserve(text.size() + 2);
            out.push_back('"');
            for (const unsigned char ch : text) {
                switch (ch) {
                    case '"':
                        out += "\\\"";
                        break;
                    case '\\':
                        out += "\\\\";
                        break;
                    case '\b':
                        out += "\\b";
                        break;
                    case '\f':
                        out += "\\f";
                        break;
                    case '\n':
                        out += "\\n";
                        break;
                    case '\r':
                        out += "\\r";
                        break;
                    case '\t':
                        out += "\\t";
                        break;
                    default:
                        if (ch < 0x20u) {
                            char buf[8];
                            std::snprintf(buf, sizeof(buf), "\\u%04x", static_cast<unsigned>(ch));
                            out += buf;
                        } else {
                            out.push_back(static_cast<char>(ch));
                        }
                        break;
                }
            }
            out.push_back('"');
            return out;
        }

        Result<std::vector<std::uint8_t>> read_file_bytes(const std::filesystem::path& path) {
            std::ifstream in(path, std::ios::binary | std::ios::ate);
            if (!in) {
                return make_diagnostic(Diag::SceneProfile, "failed to open file: " + path.string());
            }
            const auto size = in.tellg();
            if (size < 0) {
                return make_diagnostic(Diag::SceneProfile, "failed to size file: " + path.string());
            }
            std::vector<std::uint8_t> bytes(static_cast<std::size_t>(size));
            in.seekg(0, std::ios::beg);
            if (!bytes.empty() && !in.read(reinterpret_cast<char*>(bytes.data()), size)) {
                return make_diagnostic(Diag::SceneProfile, "failed to read file: " + path.string());
            }
            return bytes;
        }

        Status write_file_bytes(const std::filesystem::path& path, std::span<const std::uint8_t> bytes) {
            std::error_code ec;
            if (const auto parent = path.parent_path(); !parent.empty()) {
                std::filesystem::create_directories(parent, ec);
                if (ec) {
                    return make_diagnostic(Diag::SceneProfile,
                                           "failed to create directory " + parent.string() + ": " + ec.message());
                }
            }
            std::ofstream out(path, std::ios::binary | std::ios::trunc);
            if (!out) {
                return make_diagnostic(Diag::SceneProfile, "failed to open output file: " + path.string());
            }
            if (!bytes.empty() &&
                !out.write(reinterpret_cast<const char*>(bytes.data()), static_cast<std::streamsize>(bytes.size()))) {
                return make_diagnostic(Diag::SceneProfile, "failed to write output file: " + path.string());
            }
            out.flush();
            if (!out) {
                return make_diagnostic(Diag::SceneProfile, "failed to flush output file: " + path.string());
            }
            return {};
        }

        Status write_cache_atomic(const std::filesystem::path& path, std::span<const std::uint8_t> bytes) {
            std::error_code ec;
            if (const auto parent = path.parent_path(); !parent.empty()) {
                std::filesystem::create_directories(parent, ec);
                if (ec) {
                    return make_diagnostic(Diag::SceneProfile,
                                           "failed to create cache directory " + parent.string() + ": " + ec.message());
                }
            }
            auto tmp = path;
            tmp += ".tmp." + std::to_string(std::hash<std::thread::id>{}(std::this_thread::get_id()));
            if (const auto written = write_file_bytes(tmp, bytes); !written) {
                return written.error();
            }
            std::filesystem::rename(tmp, path, ec);
            if (ec) {
                // On Windows if another process/run already wrote the identical content-addressed file, accept it.
                std::error_code rm_ec;
                std::filesystem::remove(tmp, rm_ec);
                if (std::filesystem::exists(path, rm_ec)) {
                    return {};
                }
                return make_diagnostic(Diag::SceneProfile,
                                       "failed to commit cache entry " + path.string() + ": " + ec.message());
            }
            return {};
        }

        bool glob_match_impl(std::string_view pat, std::size_t pi, std::string_view txt, std::size_t ti) {
            while (pi < pat.size() && ti < txt.size()) {
                if (pat[pi] == '*') {
                    if (pi + 1 < pat.size() && pat[pi + 1] == '*') {
                        std::size_t next_pi = pi + 2;
                        if (next_pi < pat.size() && pat[next_pi] == '/') {
                            // "**/": matches zero or more path segments.
                            if (glob_match_impl(pat, next_pi + 1, txt, ti)) {
                                return true;
                            }
                            for (std::size_t pos = ti; pos < txt.size(); ++pos) {
                                if (txt[pos] == '/' && glob_match_impl(pat, next_pi + 1, txt, pos + 1)) {
                                    return true;
                                }
                            }
                            return false;
                        }
                        // "**": matches any characters including '/'.
                        for (std::size_t pos = ti; pos <= txt.size(); ++pos) {
                            if (glob_match_impl(pat, next_pi, txt, pos)) {
                                return true;
                            }
                        }
                        return false;
                    }
                    // Single '*': matches any sequence without '/'.
                    for (std::size_t pos = ti; pos <= txt.size(); ++pos) {
                        if (glob_match_impl(pat, pi + 1, txt, pos)) {
                            return true;
                        }
                        if (pos < txt.size() && txt[pos] == '/') {
                            break;
                        }
                    }
                    return false;
                }
                if (pat[pi] == '?') {
                    if (txt[ti] == '/') {
                        return false;
                    }
                    ++pi;
                    ++ti;
                    continue;
                }
                if (pat[pi] != txt[ti]) {
                    return false;
                }
                ++pi;
                ++ti;
            }
            while (pi < pat.size()) {
                if (pat[pi] == '*') {
                    ++pi;
                } else if (pi + 2 < pat.size() && pat[pi] == '*' && pat[pi + 1] == '*' && pat[pi + 2] == '/') {
                    pi += 3;
                } else {
                    break;
                }
            }
            return pi == pat.size() && ti == txt.size();
        }
    } // namespace

    std::optional<paint::GpuFormat> parse_gpu_format(std::string_view text) {
        const auto lower = to_lower_ascii(text);
        if (lower == "bc1" || lower == "bc1_unorm" || lower == "bc1_rgba" || lower == "dxt1") {
            return paint::GpuFormat::Bc1Unorm;
        }
        if (lower == "bc3" || lower == "bc3_unorm" || lower == "dxt5") {
            return paint::GpuFormat::Bc3Unorm;
        }
        if (lower == "bc7" || lower == "bc7_unorm") {
            return paint::GpuFormat::Bc7Unorm;
        }
        if (lower == "astc4x4" || lower == "astc_4x4" || lower == "astc_4x4_unorm" || lower == "astc-4x4") {
            return paint::GpuFormat::Astc4x4Unorm;
        }
        if (lower == "astc6x6" || lower == "astc_6x6" || lower == "astc_6x6_unorm" || lower == "astc-6x6") {
            return paint::GpuFormat::Astc6x6Unorm;
        }
        if (lower == "astc8x8" || lower == "astc_8x8" || lower == "astc_8x8_unorm" || lower == "astc-8x8") {
            return paint::GpuFormat::Astc8x8Unorm;
        }
        return std::nullopt;
    }

    std::optional<paint::GpuFormat> default_format_for_platform(std::string_view platform) {
        const auto lower = to_lower_ascii(platform);
        if (lower == "pc" || lower == "win" || lower == "win32" || lower == "win64" || lower == "windows" ||
            lower == "linux" || lower == "mac" || lower == "macos" || lower == "desktop") {
            return paint::GpuFormat::Bc7Unorm;
        }
        if (lower == "ios" || lower == "android" || lower == "mobile" || lower == "tvos") {
            return paint::GpuFormat::Astc4x4Unorm;
        }
        return std::nullopt;
    }

    std::optional<QualityPreset> parse_quality_preset(std::string_view text) {
        const auto lower = to_lower_ascii(text);
        if (lower == "fast") {
            return QualityPreset::Fast;
        }
        if (lower == "balanced" || lower == "medium" || lower == "normal") {
            return QualityPreset::Balanced;
        }
        if (lower == "high" || lower == "thorough") {
            return QualityPreset::High;
        }
        return std::nullopt;
    }

    const char* quality_preset_name(QualityPreset quality) noexcept {
        switch (quality) {
            case QualityPreset::Fast:
                return "fast";
            case QualityPreset::Balanced:
                return "balanced";
            case QualityPreset::High:
                return "high";
            default:
                return "balanced";
        }
    }

    bool glob_match(std::string_view pattern, std::string_view text) {
        const auto norm_pat = normalize_slashes(pattern);
        const auto norm_txt = normalize_slashes(text);
        return glob_match_impl(norm_pat, 0, norm_txt, 0);
    }

    std::string sha256_hex(std::span<const std::span<const std::uint8_t>> chunks) {
        Sha256 hasher;
        for (const auto& chunk : chunks) {
            hasher.update(chunk);
        }
        return hasher.finish_hex();
    }

    std::string sha256_hex(std::span<const std::uint8_t> bytes) {
        const std::array<std::span<const std::uint8_t>, 1> chunks{bytes};
        return sha256_hex(chunks);
    }

    Result<CookRules> parse_rules_json(std::string_view json) {
        JsonParser parser(json);
        auto parsed = parser.parse();
        if (!parsed) {
            return parsed.error();
        }
        if (!parsed->is_object()) {
            return make_diagnostic(Diag::SceneProfile, "rules JSON root must be an object");
        }
        const auto& root = std::get<JsonValue::Object>(parsed->data);
        CookRules rules;

        auto parse_common = [&](const JsonValue::Object& obj, std::optional<paint::GpuFormat>& fmt,
                                std::optional<QualityPreset>& qual, std::optional<float>& rdo,
                                std::optional<bool>& mips, std::optional<std::uint32_t>& min_side) -> Status {
            if (const auto it = obj.find("format"); it != obj.end()) {
                if (!it->second.is_string()) {
                    return make_diagnostic(Diag::SceneProfile, "rules 'format' must be a string");
                }
                const auto f = parse_gpu_format(std::get<std::string>(it->second.data));
                if (!f) {
                    return make_diagnostic(Diag::SceneProfile,
                                           "unknown rules 'format': " + std::get<std::string>(it->second.data));
                }
                fmt = *f;
            }
            if (const auto it = obj.find("quality"); it != obj.end()) {
                if (!it->second.is_string()) {
                    return make_diagnostic(Diag::SceneProfile, "rules 'quality' must be a string");
                }
                const auto q = parse_quality_preset(std::get<std::string>(it->second.data));
                if (!q) {
                    return make_diagnostic(Diag::SceneProfile,
                                           "unknown rules 'quality': " + std::get<std::string>(it->second.data));
                }
                qual = *q;
            }
            if (const auto it = obj.find("rdo"); it != obj.end()) {
                if (!it->second.is_number()) {
                    return make_diagnostic(Diag::SceneProfile, "rules 'rdo' must be a number");
                }
                const double val = std::get<double>(it->second.data);
                if (val < 0.0 || val > 100.0) {
                    return make_diagnostic(Diag::SceneProfile, "rules 'rdo' must be in [0, 100]");
                }
                rdo = static_cast<float>(val);
            }
            if (const auto it = obj.find("mips"); it != obj.end()) {
                if (!it->second.is_bool()) {
                    return make_diagnostic(Diag::SceneProfile, "rules 'mips' must be a boolean");
                }
                mips = std::get<bool>(it->second.data);
            }
            if (const auto it = obj.find("minSide"); it != obj.end()) {
                if (!it->second.is_number()) {
                    return make_diagnostic(Diag::SceneProfile, "rules 'minSide' must be a non-negative integer");
                }
                const double val = std::get<double>(it->second.data);
                if (val < 0.0 || val > 65536.0 || std::floor(val) != val) {
                    return make_diagnostic(Diag::SceneProfile, "rules 'minSide' must be an integer in [0, 65536]");
                }
                min_side = static_cast<std::uint32_t>(val);
            }
            return {};
        };

        if (const auto st =
                parse_common(root, rules.format, rules.quality, rules.rdo_lambda, rules.generate_mips, rules.min_side);
            !st) {
            return st.error();
        }

        if (const auto it = root.find("exclude"); it != root.end()) {
            if (!it->second.is_array()) {
                return make_diagnostic(Diag::SceneProfile, "rules 'exclude' must be an array of glob strings");
            }
            for (const auto& elem : std::get<JsonValue::Array>(it->second.data)) {
                if (!elem.is_string()) {
                    return make_diagnostic(Diag::SceneProfile, "rules 'exclude' entries must be strings");
                }
                rules.exclude.push_back(std::get<std::string>(elem.data));
            }
        }

        if (const auto it = root.find("overrides"); it != root.end()) {
            if (!it->second.is_array()) {
                return make_diagnostic(Diag::SceneProfile, "rules 'overrides' must be an array of objects");
            }
            for (const auto& elem : std::get<JsonValue::Array>(it->second.data)) {
                if (!elem.is_object()) {
                    return make_diagnostic(Diag::SceneProfile, "rules 'overrides' entries must be objects");
                }
                const auto& ov_obj = std::get<JsonValue::Object>(elem.data);
                RuleOverride ov;
                const auto pit = ov_obj.find("pattern");
                if (pit == ov_obj.end() || !pit->second.is_string() || std::get<std::string>(pit->second.data).empty()) {
                    return make_diagnostic(Diag::SceneProfile, "each rules override requires a non-empty 'pattern'");
                }
                ov.pattern = std::get<std::string>(pit->second.data);
                if (const auto st =
                        parse_common(ov_obj, ov.format, ov.quality, ov.rdo_lambda, ov.generate_mips, ov.min_side);
                    !st) {
                    return st.error();
                }
                if (const auto sit = ov_obj.find("skip"); sit != ov_obj.end()) {
                    if (!sit->second.is_bool()) {
                        return make_diagnostic(Diag::SceneProfile, "rules override 'skip' must be a boolean");
                    }
                    ov.skip = std::get<bool>(sit->second.data);
                }
                rules.overrides.push_back(std::move(ov));
            }
        }
        return rules;
    }

    std::vector<std::uint8_t> premultiply_srgb_rgba(std::span<const std::uint8_t> straight_rgba) {
        std::vector<std::uint8_t> out(straight_rgba.size());
        const std::size_t pixels = straight_rgba.size() / 4u;
        for (std::size_t i = 0; i < pixels; ++i) {
            const std::size_t off = i * 4u;
            const unsigned a = straight_rgba[off + 3u];
            out[off + 0u] = static_cast<std::uint8_t>((unsigned(straight_rgba[off + 0u]) * a + 127u) / 255u);
            out[off + 1u] = static_cast<std::uint8_t>((unsigned(straight_rgba[off + 1u]) * a + 127u) / 255u);
            out[off + 2u] = static_cast<std::uint8_t>((unsigned(straight_rgba[off + 2u]) * a + 127u) / 255u);
            out[off + 3u] = static_cast<std::uint8_t>(a);
        }
        return out;
    }

    Result<std::vector<std::uint8_t>> encode_gpu_level(paint::GpuFormat format, std::uint32_t width,
                                                       std::uint32_t height,
                                                       std::span<const std::uint8_t> premul_rgba,
                                                       const EncodeOptions& options) {
        const auto info = paint::gpu_format_info(format);
        if (!info.block_bytes || !width || !height) {
            return make_diagnostic(Diag::SceneProfile, "invalid GPU format or mip dimensions");
        }
        const std::size_t expected_rgba = std::size_t(width) * height * 4u;
        if (premul_rgba.size() != expected_rgba) {
            return make_diagnostic(Diag::SceneProfile, "RGBA buffer size does not match width * height * 4");
        }
        if (info.is_bc) {
            const std::size_t blocks =
                std::size_t(paint::gpu_format_blocks(width, 4u)) * paint::gpu_format_blocks(height, 4u);
            if (options.rdo_lambda > 0.0f && width >= 4u && height >= 4u && blocks >= 4u) {
                return encode_bc_rdo(format, width, height, premul_rgba, options);
            }
            return encode_bc_direct(format, width, height, premul_rgba, options);
        }
        if (info.is_astc) {
            return encode_astc(format, width, height, premul_rgba, options);
        }
        return make_diagnostic(Diag::SceneProfile, "unsupported GPU format");
    }

    Result<std::vector<std::uint8_t>> decode_gpu_level(paint::GpuFormat format, std::uint32_t width,
                                                       std::uint32_t height, std::span<const std::uint8_t> blocks) {
        const auto info = paint::gpu_format_info(format);
        const std::size_t expected_bytes = paint::gpu_format_level_bytes(format, width, height);
        if (!info.block_bytes || !expected_bytes || blocks.size() != expected_bytes) {
            return make_diagnostic(Diag::SceneProfile, "compressed block buffer size mismatch");
        }

        std::vector<std::uint8_t> out(std::size_t(width) * height * 4u);
        if (info.is_bc) {
            ensure_bc_encoders_initialized();
            const std::uint32_t blocks_x = paint::gpu_format_blocks(width, 4u);
            const std::uint32_t blocks_y = paint::gpu_format_blocks(height, 4u);
            for (std::uint32_t by = 0; by < blocks_y; ++by) {
                for (std::uint32_t bx = 0; bx < blocks_x; ++bx) {
                    const std::uint8_t* src = blocks.data() + (std::size_t(by) * blocks_x + bx) * info.block_bytes;
                    std::uint8_t decoded[64]{};
                    if (format == paint::GpuFormat::Bc1Unorm) {
                        rgbcx::unpack_bc1(src, decoded, true, rgbcx::bc1_approx_mode::cBC1Ideal);
                    } else if (format == paint::GpuFormat::Bc3Unorm) {
                        rgbcx::unpack_bc3(src, decoded, rgbcx::bc1_approx_mode::cBC1Ideal);
                    } else if (format == paint::GpuFormat::Bc7Unorm) {
                        if (!bc7decomp::unpack_bc7(src, reinterpret_cast<bc7decomp::color_rgba*>(decoded))) {
                            return make_diagnostic(Diag::SceneProfile, "bc7decomp::unpack_bc7 failed");
                        }
                    }
                    for (std::uint32_t dy = 0; dy < 4u; ++dy) {
                        const std::uint32_t py = by * 4u + dy;
                        if (py >= height) {
                            continue;
                        }
                        for (std::uint32_t dx = 0; dx < 4u; ++dx) {
                            const std::uint32_t px = bx * 4u + dx;
                            if (px >= width) {
                                continue;
                            }
                            const std::size_t dst_off = (std::size_t(py) * width + px) * 4u;
                            const std::size_t src_off = (std::size_t(dy) * 4u + dx) * 4u;
                            std::memcpy(out.data() + dst_off, decoded + src_off, 4u);
                        }
                    }
                }
            }
            return out;
        }

        if (info.is_astc) {
            astcenc_config config{};
            const astcenc_error cfg_err =
                astcenc_config_init(ASTCENC_PRF_LDR, info.block_width, info.block_height, 1u, ASTCENC_PRE_MEDIUM,
                                    ASTCENC_FLG_DECOMPRESS_ONLY, &config);
            if (cfg_err != ASTCENC_SUCCESS) {
                return make_diagnostic(Diag::SceneProfile, std::string("astcenc_config_init (decode) failed: ") +
                                                               astcenc_get_error_string(cfg_err));
            }
            astcenc_context* ctx = nullptr;
            const astcenc_error alloc_err = astcenc_context_alloc(&config, 1u, &ctx, nullptr);
            if (alloc_err != ASTCENC_SUCCESS || !ctx) {
                return make_diagnostic(Diag::SceneProfile, std::string("astcenc_context_alloc (decode) failed: ") +
                                                               astcenc_get_error_string(alloc_err));
            }
            struct CtxGuard {
                astcenc_context* ptr;
                ~CtxGuard() {
                    if (ptr) {
                        astcenc_context_free(ptr);
                    }
                }
            } guard{ctx};

            void* slices[1] = {out.data()};
            astcenc_image image{};
            image.dim_x = width;
            image.dim_y = height;
            image.dim_z = 1u;
            image.data_type = ASTCENC_TYPE_U8;
            image.data = slices;
            const astcenc_swizzle swizzle{ASTCENC_SWZ_R, ASTCENC_SWZ_G, ASTCENC_SWZ_B, ASTCENC_SWZ_A};
            const astcenc_error err =
                astcenc_decompress_image(ctx, blocks.data(), blocks.size(), &image, &swizzle, 0u);
            if (err != ASTCENC_SUCCESS) {
                return make_diagnostic(Diag::SceneProfile, std::string("astcenc_decompress_image failed: ") +
                                                               astcenc_get_error_string(err));
            }
            return out;
        }

        return make_diagnostic(Diag::SceneProfile, "unsupported GPU format");
    }

    CookImageResult cook_image_bytes(std::span<const std::uint8_t> source_bytes, const CookImageOptions& options) {
        CookImageResult result;
        const auto info = paint::gpu_format_info(options.format);
        if (!info.block_bytes) {
            result.status = CookStatus::Failed;
            result.reason = "invalid target GPU format";
            return result;
        }

        auto decoded = view_decode_image(source_bytes);
        if (!decoded) {
            result.status = CookStatus::Failed;
            result.reason = decoded.error().message;
            return result;
        }

        const auto& asset = *decoded;
        result.width = asset.width;
        result.height = asset.height;
        result.format = options.format;

        if (asset.encoding == paint::Encoding::GpuCompressed) {
            result.status = CookStatus::Skipped;
            result.reason = "input is already GPU-compressed KTX2";
            return result;
        }
        if (asset.encoding != paint::Encoding::SrgbStraight) {
            result.status = CookStatus::Failed;
            result.reason = "unsupported decoded pixel encoding";
            return result;
        }
        if (options.min_side > 0u && std::max(asset.width, asset.height) < options.min_side) {
            result.status = CookStatus::Skipped;
            result.reason = "smaller than min-side (" + std::to_string(asset.width) + "x" +
                            std::to_string(asset.height) + " < " + std::to_string(options.min_side) + ")";
            return result;
        }
        if (info.is_bc && ((asset.width % 4u) != 0u || (asset.height % 4u) != 0u)) {
            result.status = CookStatus::Skipped;
            result.reason = "BCn requires width and height to be multiples of 4 (" + std::to_string(asset.width) +
                            "x" + std::to_string(asset.height) + ")";
            return result;
        }

        const auto premul = premultiply_srgb_rgba(asset.bytes);
        std::vector<std::vector<std::uint8_t>> rgba_mips;
        if (options.generate_mips) {
            rgba_mips = scene_image_mips(premul, asset.width, asset.height);
        }

        const EncodeOptions enc{options.quality, options.rdo_lambda, options.threads};
        std::vector<std::vector<std::uint8_t>> encoded_levels;
        encoded_levels.reserve(1u + rgba_mips.size());

        auto lvl0 = encode_gpu_level(options.format, asset.width, asset.height, premul, enc);
        if (!lvl0) {
            result.status = CookStatus::Failed;
            result.reason = lvl0.error().message;
            return result;
        }
        encoded_levels.push_back(std::move(*lvl0));

        std::uint32_t lw = asset.width;
        std::uint32_t lh = asset.height;
        for (const auto& mip_rgba : rgba_mips) {
            lw = std::max<std::uint32_t>(1u, lw / 2u);
            lh = std::max<std::uint32_t>(1u, lh / 2u);
            auto lvl = encode_gpu_level(options.format, lw, lh, mip_rgba, enc);
            if (!lvl) {
                result.status = CookStatus::Failed;
                result.reason = lvl.error().message;
                return result;
            }
            encoded_levels.push_back(std::move(*lvl));
        }

        std::vector<std::span<const std::uint8_t>> level_spans;
        level_spans.reserve(encoded_levels.size());
        for (const auto& lvl : encoded_levels) {
            level_spans.emplace_back(lvl.data(), lvl.size());
        }

        try {
            result.ktx2_bytes = view_codecs::encode_ktx2(options.format, asset.width, asset.height, level_spans,
                                                         options.writer);
        } catch (const std::exception& e) {
            result.status = CookStatus::Failed;
            result.reason = e.what();
            return result;
        }

        result.mip_levels = static_cast<std::uint32_t>(encoded_levels.size());
        result.status = CookStatus::Cooked;
        return result;
    }

    Result<CookReport> cook_path(const CookJob& job) {
        std::error_code ec;
        if (!std::filesystem::exists(job.input, ec)) {
            return make_diagnostic(Diag::SceneProfile, "input path does not exist: " + job.input.string());
        }

        // Resolve base defaults: CLI explicit values override top-level rules defaults.
        paint::GpuFormat base_format = job.format;
        QualityPreset base_quality = job.quality;
        float base_rdo = job.rdo_lambda;
        bool base_mips = job.generate_mips;
        std::uint32_t base_min_side = job.min_side;
        std::vector<std::string> all_excludes = job.exclude_globs;

        if (job.rules) {
            if (!job.format_explicit && job.rules->format) {
                base_format = *job.rules->format;
            }
            if (!job.quality_explicit && job.rules->quality) {
                base_quality = *job.rules->quality;
            }
            if (!job.rdo_explicit && job.rules->rdo_lambda) {
                base_rdo = *job.rules->rdo_lambda;
            }
            if (!job.mips_explicit && job.rules->generate_mips) {
                base_mips = *job.rules->generate_mips;
            }
            if (!job.min_side_explicit && job.rules->min_side) {
                base_min_side = *job.rules->min_side;
            }
            for (const auto& ex : job.rules->exclude) {
                all_excludes.push_back(ex);
            }
        }

        struct FileWork {
            std::filesystem::path src;
            std::string rel;
            std::filesystem::path dst_ktx2;
            std::filesystem::path dst_raw;
        };

        std::vector<FileWork> files;
        const bool is_dir = std::filesystem::is_directory(job.input, ec);
        if (is_dir) {
            for (const auto& entry : std::filesystem::recursive_directory_iterator(job.input, ec)) {
                if (ec) {
                    return make_diagnostic(Diag::SceneProfile,
                                           "error traversing input directory " + job.input.string() + ": " +
                                               ec.message());
                }
                if (!entry.is_regular_file(ec)) {
                    continue;
                }
                if (!is_supported_source_extension(entry.path())) {
                    continue;
                }
                const auto rel_path = std::filesystem::relative(entry.path(), job.input, ec);
                if (ec) {
                    return make_diagnostic(Diag::SceneProfile, "failed to compute relative path: " + ec.message());
                }
                std::filesystem::path out_raw = job.output / rel_path;
                std::filesystem::path out_ktx2 = out_raw;
                out_ktx2 += ".ktx2";
                files.push_back({entry.path(), normalize_slashes(rel_path.generic_string()), std::move(out_ktx2),
                                 std::move(out_raw)});
            }
            std::sort(files.begin(), files.end(), [](const FileWork& a, const FileWork& b) {
                return a.rel < b.rel;
            });
        } else {
            const std::string name = job.input.filename().string();
            std::filesystem::path out_ktx2 = job.output;
            std::filesystem::path out_raw = job.output;
            if (std::filesystem::is_directory(job.output, ec) ||
                (!job.output.has_extension() && to_lower_ascii(job.output.extension().string()) != ".ktx2")) {
                out_raw = job.output / name;
                out_ktx2 = out_raw;
                out_ktx2 += ".ktx2";
            } else {
                out_raw = job.output.parent_path() / name;
            }
            files.push_back({job.input, normalize_slashes(name), std::move(out_ktx2), std::move(out_raw)});
        }

        CookReport report;
        report.entries.reserve(files.size());

        for (const auto& item : files) {
            CookEntry entry;
            entry.source = item.rel;

            CookImageOptions opts;
            opts.format = base_format;
            opts.quality = base_quality;
            opts.rdo_lambda = base_rdo;
            opts.generate_mips = base_mips;
            opts.min_side = base_min_side;
            opts.threads = job.threads;
            opts.writer = job.writer;

            bool excluded = false;
            std::string skip_reason;
            for (const auto& pat : all_excludes) {
                if (glob_match(pat, item.rel)) {
                    excluded = true;
                    skip_reason = "excluded by pattern '" + pat + "'";
                    break;
                }
            }

            if (!excluded && job.rules) {
                for (const auto& ov : job.rules->overrides) {
                    if (!glob_match(ov.pattern, item.rel)) {
                        continue;
                    }
                    if (ov.skip) {
                        excluded = true;
                        skip_reason = "skipped by rule override '" + ov.pattern + "'";
                    } else {
                        excluded = false;
                        skip_reason.clear();
                    }
                    if (ov.format) {
                        opts.format = *ov.format;
                    }
                    if (ov.quality) {
                        opts.quality = *ov.quality;
                    }
                    if (ov.rdo_lambda) {
                        opts.rdo_lambda = *ov.rdo_lambda;
                    }
                    if (ov.generate_mips) {
                        opts.generate_mips = *ov.generate_mips;
                    }
                    if (ov.min_side) {
                        opts.min_side = *ov.min_side;
                    }
                }
            }

            entry.format = opts.format;
            auto raw_bytes = read_file_bytes(item.src);
            if (!raw_bytes) {
                entry.status = CookStatus::Failed;
                entry.reason = raw_bytes.error().message;
                ++report.failed;
                report.entries.push_back(std::move(entry));
                continue;
            }

            entry.source_bytes = raw_bytes->size();
            report.total_source_bytes += entry.source_bytes;

            if (excluded) {
                entry.status = CookStatus::Skipped;
                entry.reason = skip_reason;
                if (job.copy_uncompressed) {
                    if (const auto st = write_file_bytes(item.dst_raw, *raw_bytes); !st) {
                        entry.status = CookStatus::Failed;
                        entry.reason = st.error().message;
                        ++report.failed;
                        report.entries.push_back(std::move(entry));
                        continue;
                    }
                    entry.output = normalize_slashes(item.dst_raw.generic_string());
                    entry.output_bytes = raw_bytes->size();
                    report.total_output_bytes += entry.output_bytes;
                }
                ++report.skipped;
                report.entries.push_back(std::move(entry));
                continue;
            }

            // Build deterministic cache key from cooker schema + encoding parameters + source bytes.
            char param_buf[160];
            std::snprintf(param_buf, sizeof(param_buf), "weft-cook-v1|%s|%s|rdo=%d|mips=%d|min=%u|",
                          paint::gpu_format_info(opts.format).name, quality_preset_name(opts.quality),
                          static_cast<int>(std::lround(opts.rdo_lambda * 1000.0f)), opts.generate_mips ? 1 : 0,
                          opts.min_side);
            const std::span<const std::uint8_t> key_chunks[2] = {
                {reinterpret_cast<const std::uint8_t*>(param_buf), std::strlen(param_buf)},
                {raw_bytes->data(), raw_bytes->size()}};
            entry.sha256 = sha256_hex(key_chunks);

            // Try incremental cache first.
            if (job.cache_dir) {
                const auto cache_file = *job.cache_dir / (entry.sha256 + ".ktx2");
                if (std::filesystem::exists(cache_file, ec)) {
                    if (auto cached_bytes = read_file_bytes(cache_file)) {
                        paint::Asset probed;
                        if (!view_codecs::decode_ktx2(*cached_bytes, 16384u, std::size_t(16384u) * 16384u, probed)) {
                            if (const auto st = write_file_bytes(item.dst_ktx2, *cached_bytes); !st) {
                                entry.status = CookStatus::Failed;
                                entry.reason = st.error().message;
                                ++report.failed;
                                report.entries.push_back(std::move(entry));
                                continue;
                            }
                            entry.status = CookStatus::Cooked;
                            entry.cached = true;
                            entry.format = probed.gpu_format;
                            entry.width = probed.width;
                            entry.height = probed.height;
                            entry.mip_levels = static_cast<std::uint32_t>(1u + probed.mips.size());
                            entry.output = normalize_slashes(item.dst_ktx2.generic_string());
                            entry.output_bytes = cached_bytes->size();
                            ++report.cooked;
                            ++report.cached;
                            report.total_output_bytes += entry.output_bytes;
                            report.entries.push_back(std::move(entry));
                            continue;
                        }
                    }
                }
            }

            auto cooked = cook_image_bytes(*raw_bytes, opts);
            entry.width = cooked.width;
            entry.height = cooked.height;
            entry.mip_levels = cooked.mip_levels;
            entry.reason = cooked.reason;

            if (cooked.status == CookStatus::Cooked) {
                if (const auto st = write_file_bytes(item.dst_ktx2, cooked.ktx2_bytes); !st) {
                    entry.status = CookStatus::Failed;
                    entry.reason = st.error().message;
                    ++report.failed;
                    report.entries.push_back(std::move(entry));
                    continue;
                }
                if (job.cache_dir) {
                    const auto cache_file = *job.cache_dir / (entry.sha256 + ".ktx2");
                    (void)write_cache_atomic(cache_file, cooked.ktx2_bytes);
                }
                entry.status = CookStatus::Cooked;
                entry.output = normalize_slashes(item.dst_ktx2.generic_string());
                entry.output_bytes = cooked.ktx2_bytes.size();
                ++report.cooked;
                report.total_output_bytes += entry.output_bytes;
            } else if (cooked.status == CookStatus::Skipped) {
                entry.status = CookStatus::Skipped;
                if (job.copy_uncompressed) {
                    if (const auto st = write_file_bytes(item.dst_raw, *raw_bytes); !st) {
                        entry.status = CookStatus::Failed;
                        entry.reason = st.error().message;
                        ++report.failed;
                        report.entries.push_back(std::move(entry));
                        continue;
                    }
                    entry.output = normalize_slashes(item.dst_raw.generic_string());
                    entry.output_bytes = raw_bytes->size();
                    report.total_output_bytes += entry.output_bytes;
                }
                ++report.skipped;
            } else {
                entry.status = CookStatus::Failed;
                ++report.failed;
            }

            report.entries.push_back(std::move(entry));
        }

        if (job.manifest_path) {
            const auto manifest_json = format_manifest_json(report, base_format);
            const std::span<const std::uint8_t> bytes(reinterpret_cast<const std::uint8_t*>(manifest_json.data()),
                                                      manifest_json.size());
            if (const auto st = write_file_bytes(*job.manifest_path, bytes); !st) {
                return st.error();
            }
        }

        return report;
    }

    std::string format_manifest_json(const CookReport& report, paint::GpuFormat default_format) {
        auto status_name = [](CookStatus status) noexcept {
            switch (status) {
                case CookStatus::Cooked:
                    return "cooked";
                case CookStatus::Skipped:
                    return "skipped";
                case CookStatus::Failed:
                default:
                    return "failed";
            }
        };

        std::ostringstream os;
        os << "{\n";
        os << "  \"version\": 1,\n";
        os << "  \"defaultFormat\": " << json_escape(paint::gpu_format_info(default_format).name) << ",\n";
        os << "  \"summary\": {\n";
        os << "    \"total\": " << report.entries.size() << ",\n";
        os << "    \"cooked\": " << report.cooked << ",\n";
        os << "    \"cached\": " << report.cached << ",\n";
        os << "    \"skipped\": " << report.skipped << ",\n";
        os << "    \"failed\": " << report.failed << ",\n";
        os << "    \"sourceBytes\": " << report.total_source_bytes << ",\n";
        os << "    \"outputBytes\": " << report.total_output_bytes << "\n";
        os << "  },\n";
        os << "  \"entries\": [\n";
        for (std::size_t i = 0; i < report.entries.size(); ++i) {
            const auto& e = report.entries[i];
            os << "    {\n";
            os << "      \"source\": " << json_escape(e.source) << ",\n";
            os << "      \"output\": " << json_escape(e.output) << ",\n";
            os << "      \"status\": " << json_escape(status_name(e.status)) << ",\n";
            os << "      \"cached\": " << (e.cached ? "true" : "false") << ",\n";
            os << "      \"reason\": " << json_escape(e.reason) << ",\n";
            os << "      \"format\": " << json_escape(paint::gpu_format_info(e.format).name) << ",\n";
            os << "      \"width\": " << e.width << ",\n";
            os << "      \"height\": " << e.height << ",\n";
            os << "      \"mipLevels\": " << e.mip_levels << ",\n";
            os << "      \"sourceBytes\": " << e.source_bytes << ",\n";
            os << "      \"outputBytes\": " << e.output_bytes << ",\n";
            os << "      \"sha256\": " << json_escape(e.sha256) << "\n";
            os << "    }" << (i + 1u < report.entries.size() ? "," : "") << "\n";
        }
        os << "  ]\n";
        os << "}\n";
        return os.str();
    }
} // namespace weft::cook
