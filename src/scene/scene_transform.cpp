#include "scene/scene_transform.hpp"
#include "scene/scene_values.hpp"

#include "constants/common.hpp"
#include "constants/scene.hpp"

#include <algorithm>
#include <cmath>
#include <numbers>

namespace weft {
    namespace {
        constexpr double pi = std::numbers::pi;

        using scene_values::fail;
        using scene_values::len;
    } // namespace

    SceneAffine SceneAffine::rotation(double degrees, double cx, double cy) {
        const double a = degrees * pi / constants::degrees_per_half_turn;
        const double c = std::cos(a);
        const double s = std::sin(a);
        return {c, s, -s, c, cx - cx * c + cy * s, cy - cx * s - cy * c};
    }

    SceneAffine scene_affine(std::span<const PaintOperation> operations, float w, float h) {
        SceneAffine m;
        for (const auto& op : operations) {
            // A length: absolute px plus a fraction of the reference (translate percentages use the box).
            const auto v = [&](unsigned i, double reference = 1) {
                return i < op.count ? op.args[i].absolute + op.args[i].relative * reference : 0.;
            };
            SceneAffine local;
            switch (op.kind) {
                case PaintOp::Translate:
                    local = SceneAffine::translation(v(0, w), v(1, h));
                    break;
                case PaintOp::TranslateX:
                    local = SceneAffine::translation(v(0, w), 0);
                    break;
                case PaintOp::TranslateY:
                    local = SceneAffine::translation(0, v(0, h));
                    break;
                case PaintOp::Scale:
                    local = SceneAffine::scale(v(0), op.count > 1 ? v(1) : v(0));
                    break;
                case PaintOp::ScaleX:
                    local = SceneAffine::scale(v(0), 1);
                    break;
                case PaintOp::ScaleY:
                    local = SceneAffine::scale(1, v(0));
                    break;
                case PaintOp::Rotate:
                    local = SceneAffine::rotation(v(0), v(1), v(2));
                    break;
                case PaintOp::Matrix:
                    local = {v(0), v(1), v(2), v(3), v(4), v(5)};
                    break;
                case PaintOp::Perspective:
                case PaintOp::RotateY:
                    fail("projective transform requires layer");
            }
            m = local * m;
        }
        return m;
    }

    std::optional<ScenePerspective> scene_perspective(std::span<const PaintOperation> operations) {
        if (std::none_of(operations.begin(), operations.end(), [](const auto& op) {
                return op.kind == PaintOp::Perspective || op.kind == PaintOp::RotateY;
            })) {
            return std::nullopt;
        }
        if (operations.size() != 2 || operations[0].kind != PaintOp::Perspective ||
            operations[1].kind != PaintOp::RotateY || operations[0].args[0].relative != 0 ||
            operations[1].args[0].relative != 0) {
            fail("3D transform outside perspective rotateY plane subset");
        }
        const double distance = operations[0].args[0].absolute;
        if (distance <= 0) {
            fail("perspective distance");
        }
        return ScenePerspective{distance, operations[1].args[0].absolute * pi / constants::degrees_per_half_turn};
    }

    std::array<float, 2> scene_transform_origin(const SceneStyle& style, float w, float h) {
        const auto origin = style.text(PropertyId::TransformOrigin, "50% 50%");
        if (origin == "50% 50%") {
            // Same arithmetic as len for percentages, including rounding for fractional box sizes.
            return {50.f * w / constants::percent_scale, 50.f * h / constants::percent_scale};
        }
        const std::string v(origin);
        auto a = css::split(v, ' ', {.quotes = false}).parts;
        // A third value is the depth: none but zero for a plane.
        if (a.size() == 3) {
            if (len(a[2]) != 0) {
                fail("transform-origin with a depth");
            }
            a.pop_back();
        }
        if (a.empty() || a.size() > 2) {
            fail("transform-origin " + v);
        }
        const auto vertical = [](const std::string& k) {
            return k == "top" || k == "bottom";
        };
        const auto horizontal = [](const std::string& k) {
            return k == "left" || k == "right";
        };
        // One value: top or bottom is the vertical one, the other at its center. Two keywords come in either order.
        if (a.size() == 1) {
            a.push_back("center");
            if (vertical(a[0])) {
                std::swap(a[0], a[1]);
            }
        } else if (vertical(a[0]) || horizontal(a[1])) {
            const auto keyword = [&](const std::string& k) {
                return vertical(k) || horizontal(k) || k == "center";
            };
            if (!keyword(a[0]) || !keyword(a[1]) || vertical(a[1]) || horizontal(a[0])) {
                fail("transform-origin " + v);
            }
            std::swap(a[0], a[1]);
        }
        const auto offset = [](const std::string& k, float size, const char* start, const char* end) {
            if (k == "center") {
                return size / 2;
            }
            if (k == start) {
                return 0.f;
            }
            if (k == end) {
                return size;
            }
            if (k == "top" || k == "bottom" || k == "left" || k == "right") {
                fail("transform-origin " + k);
            }
            return len(k, size);
        };
        return {offset(a[0], w, "left", "right"), offset(a[1], h, "top", "bottom")};
    }

    ScenePlane scene_plane(const SceneNode& n) {
        const auto o = scene_transform_origin(n.style, n.box[2], n.box[3]);
        const auto transform = n.style.text(PropertyId::Transform, "none");
        if (transform == "none") {
            return ScenePlane::translation(o[0] + n.box[0], o[1] + n.box[1]) * ScenePlane::translation(-o[0], -o[1]);
        }
        const auto operations = parse_scene_transform(transform).value();
        ScenePlane local;
        if (const auto p = scene_perspective(operations)) {
            local.m = {std::cos(p->radians), 0, 0, 0, 1, 0, std::sin(p->radians) / p->distance, 0, 1};
        } else {
            local = affine_plane(scene_affine(operations, n.box[2], n.box[3]));
        }
        return ScenePlane::translation(o[0] + n.box[0], o[1] + n.box[1]) * local *
               ScenePlane::translation(-o[0], -o[1]);
    }

    SceneAffine scene_node_affine(const SceneNode& n) {
        return scene_affine(parse_scene_transform(n.style.text(PropertyId::Transform, "none")).value(), n.box[2],
                            n.box[3]);
    }
} // namespace weft
