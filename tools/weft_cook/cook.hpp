#pragma once

#include "base/result.hpp"
#include "paint/gpu_format.hpp"

#include <cstddef>
#include <cstdint>
#include <filesystem>
#include <optional>
#include <span>
#include <string>
#include <string_view>
#include <vector>

// Offline texture cooker for Weft page images (PNG/JPEG/WebP -> premultiplied encoded sRGB UNORM KTX 2.0).
// Linked ONLY into the offline weft-cook tool and tests, never into the Weft runtime libraries.
namespace weft::cook {
    enum class QualityPreset : std::uint8_t {
        Fast = 0,
        Balanced = 1,
        High = 2
    };

    struct EncodeOptions {
        QualityPreset quality{QualityPreset::Balanced};
        // Rate-distortion optimization lambda for BC1/BC3/BC7 (0 disables RDO; typical range 0.5..4.0 when packaging
        // inside compressed Pak/AssetBundle/PCK archives). Ignored for ASTC.
        float rdo_lambda{0.0f};
        // 0 selects std::thread::hardware_concurrency().
        std::uint32_t threads{0};
    };

    struct CookImageOptions {
        paint::GpuFormat format{paint::GpuFormat::Bc7Unorm};
        QualityPreset quality{QualityPreset::Balanced};
        float rdo_lambda{0.0f};
        bool generate_mips{true};
        // Skip images whose max(width, height) is strictly smaller than min_side (0 disables).
        std::uint32_t min_side{32};
        std::uint32_t threads{0};
        std::string writer{"weft-cook"};
    };

    enum class CookStatus : std::uint8_t {
        Cooked = 0,
        Skipped = 1,
        Failed = 2
    };

    struct CookImageResult {
        CookStatus status{CookStatus::Failed};
        std::string reason;
        std::uint32_t width{};
        std::uint32_t height{};
        std::uint32_t mip_levels{};
        paint::GpuFormat format{paint::GpuFormat::None};
        std::vector<std::uint8_t> ktx2_bytes;
    };

    struct RuleOverride {
        std::string pattern;
        std::optional<paint::GpuFormat> format;
        std::optional<QualityPreset> quality;
        std::optional<float> rdo_lambda;
        std::optional<bool> generate_mips;
        std::optional<std::uint32_t> min_side;
        bool skip{false};
    };

    struct CookRules {
        std::optional<paint::GpuFormat> format;
        std::optional<QualityPreset> quality;
        std::optional<float> rdo_lambda;
        std::optional<bool> generate_mips;
        std::optional<std::uint32_t> min_side;
        std::vector<std::string> exclude;
        std::vector<RuleOverride> overrides;
    };

    struct CookJob {
        std::filesystem::path input;
        std::filesystem::path output;
        paint::GpuFormat format{paint::GpuFormat::Bc7Unorm};
        QualityPreset quality{QualityPreset::Balanced};
        float rdo_lambda{0.0f};
        bool generate_mips{true};
        std::uint32_t min_side{32};
        std::uint32_t threads{0};
        // Explicit CLI overrides take precedence over top-level defaults from rules (per-file rule overrides still apply).
        bool format_explicit{false};
        bool quality_explicit{false};
        bool rdo_explicit{false};
        bool mips_explicit{false};
        bool min_side_explicit{false};
        bool copy_uncompressed{false};
        std::vector<std::string> exclude_globs;
        std::optional<CookRules> rules;
        std::optional<std::filesystem::path> cache_dir;
        std::optional<std::filesystem::path> manifest_path;
        std::string writer{"weft-cook"};
    };

    struct CookEntry {
        std::string source;
        std::string output;
        CookStatus status{CookStatus::Failed};
        bool cached{false};
        std::string reason;
        paint::GpuFormat format{paint::GpuFormat::None};
        std::uint32_t width{};
        std::uint32_t height{};
        std::uint32_t mip_levels{};
        std::size_t source_bytes{};
        std::size_t output_bytes{};
        std::string sha256;
    };

    struct CookReport {
        std::vector<CookEntry> entries;
        std::size_t cooked{};
        std::size_t cached{};
        std::size_t skipped{};
        std::size_t failed{};
        std::size_t total_source_bytes{};
        std::size_t total_output_bytes{};
    };

    // Format and preset parsers (case-insensitive).
    std::optional<paint::GpuFormat> parse_gpu_format(std::string_view text);
    std::optional<paint::GpuFormat> default_format_for_platform(std::string_view platform);
    std::optional<QualityPreset> parse_quality_preset(std::string_view text);
    const char* quality_preset_name(QualityPreset quality) noexcept;

    // Glob matching over '/' separated relative paths: '*' (single segment), '**' (across '/'), '?'.
    bool glob_match(std::string_view pattern, std::string_view text);

    // Lowercase hex SHA-256 digest of arbitrary byte spans.
    std::string sha256_hex(std::span<const std::span<const std::uint8_t>> chunks);
    std::string sha256_hex(std::span<const std::uint8_t> bytes);

    // Parses a weft-cook JSON rules file.
    Result<CookRules> parse_rules_json(std::string_view json);

    // Premultiplies straight encoded sRGB RGBA8 matching ScenePreparer::page_image: (c * a + 127) / 255.
    std::vector<std::uint8_t> premultiply_srgb_rgba(std::span<const std::uint8_t> straight_rgba);

    // Encodes one premultiplied encoded sRGB RGBA8 mip level into GPU compressed blocks.
    Result<std::vector<std::uint8_t>> encode_gpu_level(paint::GpuFormat format, std::uint32_t width,
                                                       std::uint32_t height,
                                                       std::span<const std::uint8_t> premul_rgba,
                                                       const EncodeOptions& options = {});

    // Decodes one compressed mip level back to RGBA8 (used by verification and tests).
    Result<std::vector<std::uint8_t>> decode_gpu_level(paint::GpuFormat format, std::uint32_t width,
                                                       std::uint32_t height, std::span<const std::uint8_t> blocks);

    // Decodes a PNG/JPEG/WebP byte buffer and cooks it into a Weft KTX 2.0 binary.
    CookImageResult cook_image_bytes(std::span<const std::uint8_t> source_bytes, const CookImageOptions& options = {});

    // Cooks a single image file or recursively cooks a directory tree, with optional incremental cache and manifest.
    Result<CookReport> cook_path(const CookJob& job);

    // Serializes a CookReport to JSON (as written to --manifest).
    std::string format_manifest_json(const CookReport& report, paint::GpuFormat default_format);
} // namespace weft::cook
