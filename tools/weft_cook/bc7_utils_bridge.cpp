// Minimal utils:: implementations needed by third_party/bc7enc_rdo/source/rdo_bc_encoder.cpp.
// Avoids compiling upstream utils.cpp (which bundles a second copy of lodepng and miniz).
#include "utils.h"

#include <algorithm>
#include <cstdint>
#include <vector>

namespace utils {
    float compute_block_max_std_dev(const color_quad_u8* pPixels, uint32_t block_width, uint32_t block_height,
                                    uint32_t num_comps) {
        if (!pPixels || !block_width || !block_height || !num_comps) {
            return 0.0f;
        }
        const uint32_t comps = std::min<uint32_t>(num_comps, 4u);
        tracked_stat comp_stats[4];
        for (uint32_t y = 0; y < block_height; ++y) {
            for (uint32_t x = 0; x < block_width; ++x) {
                const color_quad_u8& pixel = pPixels[x + y * block_width];
                for (uint32_t c = 0; c < comps; ++c) {
                    comp_stats[c].update(pixel.m_c[c]);
                }
            }
        }
        float max_std_dev = 0.0f;
        for (uint32_t c = 0; c < comps; ++c) {
            max_std_dev = std::max(max_std_dev, comp_stats[c].get_std_dev());
        }
        return max_std_dev;
    }

    uint32_t image_u8::flood_fill(int x, int y, const color_quad_u8& c, const color_quad_u8& b,
                                  std::vector<pixel_coord>* pSet_pixels) {
        if (c == b || !flood_fill_is_inside(x, y, b)) {
            return 0;
        }
        struct Coord {
            int x;
            int y;
        };
        std::vector<Coord> stack;
        stack.reserve(256);
        stack.push_back({x, y});
        uint32_t total = 0;
        while (!stack.empty()) {
            const Coord cur = stack.back();
            stack.pop_back();
            if (!flood_fill_is_inside(cur.x, cur.y, b)) {
                continue;
            }
            (*this)(static_cast<uint32_t>(cur.x), static_cast<uint32_t>(cur.y)) = c;
            ++total;
            if (pSet_pixels) {
                pSet_pixels->push_back(pixel_coord(static_cast<uint32_t>(cur.x), static_cast<uint32_t>(cur.y)));
            }
            if (flood_fill_is_inside(cur.x - 1, cur.y, b)) {
                stack.push_back({cur.x - 1, cur.y});
            }
            if (flood_fill_is_inside(cur.x + 1, cur.y, b)) {
                stack.push_back({cur.x + 1, cur.y});
            }
            if (flood_fill_is_inside(cur.x, cur.y - 1, b)) {
                stack.push_back({cur.x, cur.y - 1});
            }
            if (flood_fill_is_inside(cur.x, cur.y + 1, b)) {
                stack.push_back({cur.x, cur.y + 1});
            }
        }
        return total;
    }

    bool save_png(const char* /*pFilename*/, const image_u8& /*img*/, bool /*save_alpha*/) {
        return false;
    }
} // namespace utils
