#include "cook.hpp"

#include <cstdlib>
#include <filesystem>
#include <fstream>
#include <iostream>
#include <sstream>
#include <string>
#include <string_view>

namespace {
    void print_usage(std::ostream& out) {
        out << "Usage: weft-cook --input <file-or-dir> --output <file-or-dir> [options]\n"
               "\n"
               "Converts Weft page images (PNG/JPEG/WebP) into GPU block-compressed premultiplied\n"
               "encoded sRGB UNORM KTX 2.0 files (.png.ktx2 sidecars for directory cooking).\n"
               "\n"
               "Options:\n"
               "  -i, --input <path>        Source image file or directory (required)\n"
               "  -o, --output <path>       Output KTX2 file or directory (required)\n"
               "  --platform <name>         Platform preset: pc|windows|macos|linux (BC7),\n"
               "                            ios|android|mobile (ASTC 4x4)\n"
               "  --format <fmt>            Target GPU format: bc7|bc3|bc1|astc4x4|astc6x6|astc8x8\n"
               "  --quality <preset>        Encoder quality: fast|balanced|high (default: balanced)\n"
               "  --rdo <lambda>            BCn RDO lambda (0 disables, e.g. 1.0..2.5 for Pak/PCK)\n"
               "  --min-side <px>           Skip images with max(w, h) < px (default: 32; 0 disables)\n"
               "  --no-mips                 Disable mipmap generation (level 0 only)\n"
               "  --mips                    Enable mipmap generation (default)\n"
               "  --exclude <glob>          Skip matching relative paths (repeatable)\n"
               "  --rules <json>            Load rules/overrides JSON file\n"
               "  --cache-dir <dir>         SHA-256 content-addressed incremental cache directory\n"
               "  --manifest <json>         Write JSON cook report to path\n"
               "  --copy-uncompressed       Copy skipped source files into output directory\n"
               "  --threads <n>             Worker thread count (0 = hardware concurrency)\n"
               "  -q, --quiet               Suppress per-file progress output\n"
               "  -h, --help                Show this help\n";
    }
} // namespace

int main(int argc, char** argv) {
    using namespace weft::cook;
    CookJob job;
    bool quiet = false;
    std::optional<std::filesystem::path> rules_path;

    auto next_arg = [&](int& idx, std::string_view flag) -> std::optional<std::string_view> {
        if (idx + 1 >= argc) {
            std::cerr << "weft-cook: missing value for " << flag << "\n";
            return std::nullopt;
        }
        return std::string_view(argv[++idx]);
    };

    for (int i = 1; i < argc; ++i) {
        const std::string_view arg(argv[i]);
        if (arg == "-h" || arg == "--help") {
            print_usage(std::cout);
            return 0;
        }
        if (arg == "-q" || arg == "--quiet") {
            quiet = true;
            continue;
        }
        if (arg == "--no-mips") {
            job.generate_mips = false;
            job.mips_explicit = true;
            continue;
        }
        if (arg == "--mips") {
            job.generate_mips = true;
            job.mips_explicit = true;
            continue;
        }
        if (arg == "--copy-uncompressed") {
            job.copy_uncompressed = true;
            continue;
        }
        if (arg == "-i" || arg == "--input") {
            const auto val = next_arg(i, arg);
            if (!val) {
                return 2;
            }
            job.input = std::filesystem::path(*val);
            continue;
        }
        if (arg == "-o" || arg == "--output") {
            const auto val = next_arg(i, arg);
            if (!val) {
                return 2;
            }
            job.output = std::filesystem::path(*val);
            continue;
        }
        if (arg == "--platform") {
            const auto val = next_arg(i, arg);
            if (!val) {
                return 2;
            }
            const auto fmt = default_format_for_platform(*val);
            if (!fmt) {
                std::cerr << "weft-cook: unknown platform '" << *val << "'\n";
                return 2;
            }
            if (!job.format_explicit) {
                job.format = *fmt;
                job.format_explicit = true;
            }
            continue;
        }
        if (arg == "--format") {
            const auto val = next_arg(i, arg);
            if (!val) {
                return 2;
            }
            const auto fmt = parse_gpu_format(*val);
            if (!fmt) {
                std::cerr << "weft-cook: unknown format '" << *val << "'\n";
                return 2;
            }
            job.format = *fmt;
            job.format_explicit = true;
            continue;
        }
        if (arg == "--quality") {
            const auto val = next_arg(i, arg);
            if (!val) {
                return 2;
            }
            const auto q = parse_quality_preset(*val);
            if (!q) {
                std::cerr << "weft-cook: unknown quality '" << *val << "'\n";
                return 2;
            }
            job.quality = *q;
            job.quality_explicit = true;
            continue;
        }
        if (arg == "--rdo") {
            const auto val = next_arg(i, arg);
            if (!val) {
                return 2;
            }
            try {
                const float lambda = std::stof(std::string(*val));
                if (lambda < 0.0f || lambda > 100.0f) {
                    std::cerr << "weft-cook: --rdo must be in [0, 100]\n";
                    return 2;
                }
                job.rdo_lambda = lambda;
                job.rdo_explicit = true;
            } catch (...) {
                std::cerr << "weft-cook: invalid --rdo value '" << *val << "'\n";
                return 2;
            }
            continue;
        }
        if (arg == "--min-side") {
            const auto val = next_arg(i, arg);
            if (!val) {
                return 2;
            }
            try {
                const long long v = std::stoll(std::string(*val));
                if (v < 0 || v > 65536) {
                    std::cerr << "weft-cook: --min-side must be in [0, 65536]\n";
                    return 2;
                }
                job.min_side = static_cast<std::uint32_t>(v);
                job.min_side_explicit = true;
            } catch (...) {
                std::cerr << "weft-cook: invalid --min-side value '" << *val << "'\n";
                return 2;
            }
            continue;
        }
        if (arg == "--threads") {
            const auto val = next_arg(i, arg);
            if (!val) {
                return 2;
            }
            try {
                const long long v = std::stoll(std::string(*val));
                if (v < 0 || v > 256) {
                    std::cerr << "weft-cook: --threads must be in [0, 256]\n";
                    return 2;
                }
                job.threads = static_cast<std::uint32_t>(v);
            } catch (...) {
                std::cerr << "weft-cook: invalid --threads value '" << *val << "'\n";
                return 2;
            }
            continue;
        }
        if (arg == "--exclude") {
            const auto val = next_arg(i, arg);
            if (!val) {
                return 2;
            }
            job.exclude_globs.emplace_back(*val);
            continue;
        }
        if (arg == "--rules") {
            const auto val = next_arg(i, arg);
            if (!val) {
                return 2;
            }
            rules_path = std::filesystem::path(*val);
            continue;
        }
        if (arg == "--cache-dir") {
            const auto val = next_arg(i, arg);
            if (!val) {
                return 2;
            }
            job.cache_dir = std::filesystem::path(*val);
            continue;
        }
        if (arg == "--manifest") {
            const auto val = next_arg(i, arg);
            if (!val) {
                return 2;
            }
            job.manifest_path = std::filesystem::path(*val);
            continue;
        }
        std::cerr << "weft-cook: unknown option '" << arg << "'\n";
        print_usage(std::cerr);
        return 2;
    }

    if (job.input.empty() || job.output.empty()) {
        std::cerr << "weft-cook: --input and --output are required\n";
        print_usage(std::cerr);
        return 2;
    }

    if (rules_path) {
        std::ifstream in(*rules_path, std::ios::binary);
        if (!in) {
            std::cerr << "weft-cook: failed to open rules file: " << rules_path->string() << "\n";
            return 1;
        }
        std::ostringstream ss;
        ss << in.rdbuf();
        auto parsed = parse_rules_json(ss.str());
        if (!parsed) {
            std::cerr << "weft-cook: " << parsed.error().message << "\n";
            return 1;
        }
        job.rules = std::move(*parsed);
    }

    auto report = cook_path(job);
    if (!report) {
        std::cerr << "weft-cook: " << report.error().message << "\n";
        return 1;
    }

    if (!quiet) {
        for (const auto& entry : report->entries) {
            if (entry.status == CookStatus::Cooked) {
                std::cout << (entry.cached ? "[cached]  " : "[cooked]  ") << entry.source << " -> " << entry.output
                          << " (" << weft::paint::gpu_format_info(entry.format).name << " " << entry.width << "x"
                          << entry.height << ", " << entry.mip_levels << " mips, " << entry.output_bytes
                          << " bytes)\n";
            } else if (entry.status == CookStatus::Skipped) {
                std::cout << "[skipped] " << entry.source << " (" << entry.reason << ")\n";
            } else {
                std::cerr << "[failed]  " << entry.source << " (" << entry.reason << ")\n";
            }
        }
        std::cout << "weft-cook: " << report->cooked << " cooked (" << report->cached << " cached), "
                  << report->skipped << " skipped, " << report->failed << " failed.\n";
    } else if (report->failed > 0) {
        for (const auto& entry : report->entries) {
            if (entry.status == CookStatus::Failed) {
                std::cerr << "[failed]  " << entry.source << " (" << entry.reason << ")\n";
            }
        }
    }

    return report->failed == 0 ? 0 : 1;
}
