// The forgiving style profile (StyleProfile::forgiving, WEFT_PAGE_FORGIVING_CSS): style sheets parsed as CSS Syntax
// parses them, with cascade layers, @media, @supports, @property, @keyframes and nesting; the selectors of Selectors 4;
// logical properties; colors and calc() computed to the forms the scene draws; and what is outside the profile dropped
// with a warning instead of failing the sheet. Each check is the browser's answer for the same sheet and document.
#include "scene/scene.hpp"
#include "scene/scene_filter.hpp"
#include "style/style.hpp"
#include "support/check.hpp"
#include "constants/common.hpp"

#include <algorithm>
#include <cmath>
#include <iostream>
#include <map>
#include <string>
#include <utility>
#include <vector>

using namespace weft;

namespace {
    using weft::testing::require;

    // A document of elements: tag, attributes, children (text nodes as "#text" with data in "text").
    struct Element {
        std::string tag;
        std::map<std::string, std::string> attributes;
        std::vector<Element> children;
        std::string text;
    };

    std::uint32_t next_slot = 1;

    DomSnapshot snapshot(const Element& e) {
        DomSnapshot n;
        n.identity = {1, next_slot++, 1};
        if (e.tag == "#text") {
            n.type = constants::text_node_type;
            n.local_name = "#text";
            n.data = e.text;
            return n;
        }
        n.type = constants::element_node_type;
        n.local_name = e.tag;
        n.namespace_uri = constants::xhtml_namespace_uri;
        for (const auto& [k, v] : e.attributes) {
            n.attributes.emplace(k, v);
        }
        for (const auto& c : e.children) {
            n.children.push_back(snapshot(c));
        }
        return n;
    }

    const ComputedStyle* by_id(const DomSnapshot& dom, const ComputedStyle& style, const std::string& id) {
        if (const auto it = dom.attributes.find("id"); it != dom.attributes.end() && it->second == id) {
            return &style;
        }
        std::size_t i{};
        for (const auto& c : dom.children) {
            if (c.type != constants::element_node_type) {
                continue;
            }
            if (const auto* found = by_id(c, style.children[i++], id)) {
                return found;
            }
        }
        return nullptr;
    }

    struct Result {
        DomSnapshot dom;
        ComputedStyle style;

        std::string value(const std::string& id, PropertyId property) const {
            const auto* s = by_id(dom, style, id);
            require(s != nullptr, "no element #" + id);
            const auto* v = s->values.find(property);
            return v ? v->text() : std::string("<none>");
        }
    };

    Result cascade(const std::string& sheet, const Element& root, float width = 800, float height = 600) {
        Result r;
        r.dom = snapshot(root);
        r.style = compute_style(r.dom, sheet, scene_style_profile(true), width, height);
        return r;
    }

    void same(const std::string& got, const std::string& want, const std::string& what) {
        require(got == want, what + ": got '" + got + "', want '" + want + "'");
    }

    Element el(std::string tag, std::string id, std::string cls = "", std::vector<Element> children = {}) {
        Element e{std::move(tag), {}, std::move(children), {}};
        if (!id.empty()) {
            e.attributes["id"] = std::move(id);
        }
        if (!cls.empty()) {
            e.attributes["class"] = std::move(cls);
        }
        return e;
    }

    // Cascade layers (CSS Cascade 5 §6.4): later layers win, unlayered rules win over layered ones whatever their
    // specificity, and important declarations reverse the layer order.
    void layers() {
        const std::string sheet = "@layer base, utilities;"
                                  "@layer utilities { .u { color: #00ff00 } }"
                                  "@layer base { button.b:not(:disabled) { color: #ff0000 } #x { width: 1px } }"
                                  ".plain { width: 2px }"
                                  "@layer a { .imp { height: 1px !important } }"
                                  ".imp { height: 2px !important }"
                                  "@layer outer { @layer inner { .n { width: 3px } } .n { width: 4px } }";
        const auto r = cascade(sheet, el("html", "root", "",
                                         {el("button", "btn", "b u"), el("div", "x", "plain"), el("div", "i", "imp"),
                                          el("div", "nested", "n")}));
        same(r.value("btn", PropertyId::Color), "#00ff00", "a later layer beats a more specific earlier one");
        same(r.value("x", PropertyId::Width), "2px", "an unlayered rule beats a layered #id");
        same(r.value("i", PropertyId::Height), "1px", "important declarations reverse the layer order");
        same(r.value("nested", PropertyId::Width), "4px", "a layer's own rules come after its sublayers");
    }

    // @media and @supports as the profile answers them; the viewport is the cascade's.
    void conditions() {
        const std::string sheet = "@media (hover: hover) { .h { width: 1px } }"
                                  "@media (min-width: 600px) { .w { height: 5px } }"
                                  "@media (width >= 40rem) and (orientation: landscape) { .r { height: 6px } }"
                                  "@media print { .p { width: 9px } }"
                                  "@supports (color: color-mix(in lab, red, red)) { .s { width: 3px } }"
                                  "@supports (-webkit-hyphens: none) { .t { width: 4px } }"
                                  "@supports not (margin-trim: inline) { .m { width: 5px } }";
        const auto doc = el("html", "root", "", {el("div", "a", "h w r p s t m")});
        const auto wide = cascade(sheet, doc, 800, 600);
        same(wide.value("a", PropertyId::Height), "6px", "a range and orientation hold in a wide viewport");
        same(wide.value("a", PropertyId::Width), "5px", "@supports not of an unsupported property holds");
        const auto narrow = cascade(".x{}" + sheet, doc, 500, 600);
        same(narrow.value("a", PropertyId::Height), "<none>", "min-width fails in a narrow viewport");
        const auto hover = cascade("@media (hover: hover) { .h { width: 1px } } @media print { .h { width: 9px } }",
                                   el("html", "root", "", {el("div", "a", "h")}));
        same(hover.value("a", PropertyId::Width), "1px", "the device hovers and is no printer");
        const auto supports = cascade("@supports (color: color-mix(in lab, red, red)) { .s { width: 3px } }"
                                      "@supports (-webkit-hyphens: none) { .s { width: 4px } }",
                                      el("html", "root", "", {el("div", "a", "s")}));
        same(supports.value("a", PropertyId::Width), "3px", "color-mix() is supported, -webkit-hyphens is not");

        // A compiled sheet tells its owner when the viewport changes which rules match.
        CompiledStyle compiled("@media (min-width: 600px) { .w { height: 5px } }", scene_style_profile(true));
        compiled.set_viewport(800, 600);
        require(!compiled.set_viewport(900, 600), "a viewport that changes no condition's outcome");
        require(compiled.set_viewport(500, 600), "a viewport that changes a condition's outcome");
    }

    // @property: a registered property's initial value stands where nothing set it, and one that does not inherit
    // starts from it in every element.
    void registered_properties() {
        const std::string sheet = "@property --x { syntax: \"*\"; inherits: false; initial-value: 3px }"
                                  "@property --y { syntax: \"*\"; inherits: true; initial-value: 7px }"
                                  ".p { --x: 9px; --y: 8px } .c { width: var(--x); height: var(--y) }"
                                  ".d { width: var(--x); height: var(--y) }";
        const auto r =
            cascade(sheet, el("html", "root", "",
                              {el("div", "parent", "p", {el("div", "child", "c")}), el("div", "alone", "d")}));
        same(r.value("child", PropertyId::Width), "3px", "a non-inherited registered property does not inherit");
        same(r.value("child", PropertyId::Height), "8px", "an inherited registered property inherits");
        same(r.value("alone", PropertyId::Width), "3px", "a registered property's initial value");
        same(r.value("alone", PropertyId::Height), "7px", "an inherited one's initial value at the root");

        // A memoized branch shares inherited tokens and their serialization. Neither a parent's local values
        // nor a sibling's overrides may leak into the branch, even when the memo goes away.
        CompiledStyle compiled(sheet + ".override { --y: 11px }", scene_style_profile(true));
        StyleMemo memo;
        auto dom = snapshot(el("div", "p", "p", {el("div", "a", "c"), el("div", "b", "c")}));
        ComputedStyle out;
        compiled.update(dom, nullptr, out, memo, 1);
        const auto before = out;
        const auto& first = before.children[0].custom_properties;
        require(before.custom_properties.at("--x") == "9px" && !first.values().contains("--x") &&
                    first.at("--y") == "8px" && &first.values() == &before.children[1].custom_properties.values(),
                "siblings share just the inheritable table");
        auto changed = dom;
        changed.children[0].attributes["class"] = "c override";
        compiled.update(changed, &dom, out, memo, 2);
        require(out.children[0].custom_properties.at("--y") == "11px" &&
                    out.children[1].custom_properties.at("--y") == "8px" && first.at("--y") == "8px",
                "overriding a property leaves siblings and old snapshots alone");
        compiled.update(dom, &changed, out, memo, 3);
        memo.clear();
        require(out == before && out.children[0].custom_properties.at("--y") == "8px",
                "a memo hit retains its own environment");
    }

    // Colors computed to #rrggbb when opaque and rgba() otherwise, from every CSS Color 4 and 5 form.
    void colors() {
        const std::string sheet =
            ".a { color: oklch(62.7955% 0.257627 29.2339) }"
            ".b { color: color-mix(in oklab, #d4a843 20%, transparent) }"
            ".c { color: #0000 } .d { color: gold } .e { color: hsl(120 100% 50%) }"
            ".f { color: rgb(255 0 0 / 50%) } .g { color: #ff000080 } .h { color: lab(54.2917% 80.8125 69.8851) }"
            ".i { color: color(srgb 0 0 1) } .j { color: hwb(240 0% 0%) }"
            ".k { color: #123456; background-color: color-mix(in srgb, currentcolor 50%, #ffffff) }"
            ".l { box-shadow: 0 0 2px oklch(0% 0 0 / 0.5) }";
        Element root = el("html", "root");
        for (const auto* id : {"a", "b", "c", "d", "e", "f", "g", "h", "i", "j", "k", "l"}) {
            root.children.push_back(el("div", id, id));
        }
        const auto r = cascade(sheet, root);
        same(r.value("a", PropertyId::Color), "#ff0000", "oklch() of sRGB red");
        same(r.value("b", PropertyId::Color), "rgba(212, 168, 67, 0.2)", "a color mixed with transparent");
        same(r.value("c", PropertyId::Color), "rgba(0, 0, 0, 0)", "#rgba");
        same(r.value("d", PropertyId::Color), "#ffd700", "a named color");
        same(r.value("e", PropertyId::Color), "#00ff00", "hsl()");
        same(r.value("f", PropertyId::Color), "rgba(255, 0, 0, 0.5)", "modern rgb() with / alpha");
        same(r.value("g", PropertyId::Color), "rgba(255, 0, 0, 0.502)", "#rrggbbaa");
        same(r.value("h", PropertyId::Color), "#ff0000", "lab() of sRGB red");
        same(r.value("i", PropertyId::Color), "#0000ff", "color(srgb)");
        same(r.value("j", PropertyId::Color), "#0000ff", "hwb()");
        same(r.value("k", PropertyId::BackgroundColor), "#899aab", "currentcolor in color-mix() is the element's");
        same(r.value("l", PropertyId::BoxShadow), "0 0 2px rgba(0, 0, 0, 0.5)", "a color inside a shadow");
    }

    // calc(), min(), max() and clamp() simplified; logical properties as physical ones.
    void math_and_logical() {
        const std::string sheet = ":root { --spacing: .25rem }"
                                  ".a { width: calc(var(--spacing) * 4); height: calc(100% - 2rem) }"
                                  ".b { width: calc(infinity * 1px); height: max(10px, 2rem); border-radius: "
                                  "3.40282e38px }"
                                  ".c { padding-inline: 4px 8px; margin-block: 2px; inset-inline: 0 }"
                                  ".d { border-start-start-radius: 3px; inline-size: 5px; min-block-size: 6px }";
        const auto r =
            cascade(sheet, el("html", "root", "",
                              {el("div", "a", "a"), el("div", "b", "b"), el("div", "c", "c"), el("div", "d", "d")}));
        same(r.value("a", PropertyId::Width), "16px", "calc() of a rem variable times a number");
        same(r.value("a", PropertyId::Height), "calc(100% - 32px)", "a percentage minus rem");
        same(r.value("b", PropertyId::Width), "1e+07px", "infinity clamps to a large finite length");
        same(r.value("b", PropertyId::BorderTopLeftRadius), "1e+07px",
             "a number beyond the range clamps to it (Tailwind's rounded-full)");
        same(r.value("b", PropertyId::Height), "32px", "max() of px and rem");
        same(r.value("c", PropertyId::PaddingLeft), "4px", "padding-inline's start");
        same(r.value("c", PropertyId::PaddingRight), "8px", "padding-inline's end");
        same(r.value("c", PropertyId::MarginTop), "2px", "margin-block, one value");
        same(r.value("c", PropertyId::MarginBottom), "2px", "margin-block, one value for both");
        same(r.value("c", PropertyId::Left), "0", "inset-inline");
        same(r.value("d", PropertyId::BorderTopLeftRadius), "3px", "border-start-start-radius");
        same(r.value("d", PropertyId::Width), "5px", "inline-size");
        same(r.value("d", PropertyId::MinHeight), "6px", "min-block-size");
    }

    // Selectors 4: :is(), :where(), :not(), structural pseudo-classes and sibling combinators; pseudo-element rules
    // do not style their originating element.
    void selectors() {
        const std::string sheet =
            "li:first-child { width: 1px } li:last-child { height: 1px }"
            "li:nth-child(2n) { color: #00ff00 } .a + .b { width: 7px } .a ~ .c { height: 8px }"
            ":is(.x, .y) .z { width: 9px } :where(.q) .r { width: 1px } .r { width: 2px }"
            "div:not(.n) { opacity: 0.5 } .e::before { width: 3px } .e::placeholder { width: 4px }"
            ".v:empty { height: 2px } .w:only-child { height: 3px }";
        const auto r =
            cascade(sheet, el("html", "root", "",
                              {el("ul", "list", "", {el("li", "one"), el("li", "two"), el("li", "three")}),
                               el("p", "s", "", {el("i", "a", "a"), el("i", "b", "b"), el("i", "c", "c")}),
                               el("section", "y", "y", {el("span", "z", "z")}),
                               el("section", "q", "q", {el("span", "r", "r")}), el("div", "n", "n"),
                               el("div", "e", "e"), el("div", "v", "v"), el("p", "only", "", {el("b", "w", "w")})}));
        same(r.value("one", PropertyId::Width), "1px", ":first-child");
        same(r.value("three", PropertyId::Height), "1px", ":last-child");
        same(r.value("two", PropertyId::Color), "#00ff00", ":nth-child(2n)");
        same(r.value("b", PropertyId::Width), "7px", "the next-sibling combinator");
        same(r.value("c", PropertyId::Height), "8px", "the subsequent-sibling combinator");
        same(r.value("z", PropertyId::Width), "9px", ":is()");
        same(r.value("r", PropertyId::Width), "2px", ":where() has no specificity");
        same(r.value("n", PropertyId::Opacity), "<none>", ":not()");
        same(r.value("e", PropertyId::Width), "<none>", "a pseudo-element's rule styles no element");
        same(r.value("e", PropertyId::Opacity), "0.5", ":not() elsewhere");
        same(r.value("v", PropertyId::Height), "2px", ":empty");
        same(r.value("w", PropertyId::Height), "3px", ":only-child");
    }

    // CSS Nesting: & is the parent rule's selector; a nested rule without & is a descendant of it; a nested @media
    // holds the parent's declarations.
    void nesting() {
        const std::string sheet = ".p { width: 1px; & .q { width: 2px } > .r { width: 3px } &.s { width: 4px }"
                                  " @media (hover: hover) { height: 5px } }";
        const auto r =
            cascade(sheet, el("html", "root", "",
                              {el("div", "p", "p", {el("i", "q", "q"), el("i", "r", "r")}), el("div", "ps", "p s")}));
        same(r.value("p", PropertyId::Width), "1px", "the parent rule");
        same(r.value("q", PropertyId::Width), "2px", "& and a descendant");
        same(r.value("r", PropertyId::Width), "3px", "a relative selector");
        same(r.value("ps", PropertyId::Width), "4px", "&.class");
        same(r.value("p", PropertyId::Height), "5px", "declarations in a nested @media");
    }

    // border-color is a box shorthand of the sides' colors: each side cascades with the same side of the other rules, so
    // a class's border-color beats the side colors of a less specific `border: 0 solid` (Tailwind's preflight).
    void borders() {
        const std::string sheet = "*, ::after, ::before { border: 0 solid }"
                                  ":root { --c: #ff0000 }"
                                  ".b { border-width: 1px }"
                                  ".one { border-color: #00ff00 }"
                                  ".var { border-color: var(--c) }"
                                  ".two { border-color: #ff0000 #0000ff }"
                                  ".side { border-color: #ff0000; border-left-color: #0000ff }";
        const auto r = cascade(sheet, el("html", "root", "",
                                         {el("div", "one", "b one"), el("div", "var", "b var"),
                                          el("div", "two", "b two"), el("div", "side", "b side")}));
        same(r.value("one", PropertyId::BorderTopColor), "#00ff00", "a class's border-color beats the reset's");
        same(r.value("one", PropertyId::BorderLeftColor), "#00ff00", "on every side");
        same(r.value("var", PropertyId::BorderBottomColor), "#ff0000", "through var()");
        same(r.value("two", PropertyId::BorderBottomColor), "#ff0000", "two values: top and bottom");
        same(r.value("two", PropertyId::BorderRightColor), "#0000ff", "two values: right and left");
        same(r.value("side", PropertyId::BorderLeftColor), "#0000ff", "a later side longhand beats the shorthand");
        same(r.value("side", PropertyId::BorderTopColor), "#ff0000", "the other sides keep the shorthand's");
        // outline: width, style and color in any order; none and auto are styles.
        const auto o = cascade(".a { outline: #00ff00 2px dashed } .b { outline: none } .c { outline: auto }",
                               el("html", "root", "", {el("div", "a", "a"), el("div", "b", "b"), el("div", "c", "c")}));
        same(o.value("a", PropertyId::OutlineWidth), "2px", "the outline's width");
        same(o.value("a", PropertyId::OutlineStyle), "dashed", "the outline's style");
        same(o.value("a", PropertyId::OutlineColor), "#00ff00", "the outline's color");
        same(o.value("b", PropertyId::OutlineStyle), "none", "outline: none");
        same(o.value("c", PropertyId::OutlineStyle), "auto", "outline: auto");
        same(o.value("c", PropertyId::OutlineWidth), "medium", "an outline's width left out");
    }

    // ::before and ::after (ComputedStyle::generated): computed as children of their element from the rules whose
    // subject is that pseudo-element of it, a box only when a rule gives content other than normal and none.
    void generated() {
        const std::string sheet = "*, ::after, ::before { margin: 0px }"
                                  ".a { color: #00ff00; font-size: 20px }"
                                  ".a::before { content: \"x\"; color: #ff0000 }"
                                  ".a::after { content: '' }"
                                  ".b::after { content: none }"
                                  ".c::before { color: #ff0000 }"
                                  "*::after { position: absolute }"
                                  ".d::after { content: 'd' } .d.on::after { color: #0000ff }";
        const auto r =
            cascade(sheet, el("html", "root", "",
                              {el("div", "a", "a"), el("div", "b", "b"), el("div", "c", "c"), el("div", "d", "d")}));
        const auto* a = by_id(r.dom, r.style, "a");
        require(a && a->generated.size() == 2 && a->generated[0].local_name == "::before" &&
                    a->generated[1].local_name == "::after" && is_generated(a->generated[0].identity) &&
                    originating(a->generated[0].identity) == a->identity,
                "::before then ::after, of identities their element's");
        const auto value = [](const ComputedStyle& s, PropertyId id) {
            const auto* v = s.values.find(id);
            return v ? std::string(v->text()) : std::string("<none>");
        };
        same(value(a->generated[0], PropertyId::Color), "#ff0000", "the pseudo-element's own rule");
        same(value(a->generated[1], PropertyId::Color), "#00ff00", "it inherits from its element");
        same(value(a->generated[1], PropertyId::Position), "absolute", "*::after gives every ::after a style");
        require(a->generated[0].generated.empty(), "a generated box generates none");
        require(by_id(r.dom, r.style, "b")->generated.empty(), "content: none makes no box");
        require(by_id(r.dom, r.style, "c")->generated.empty(), "without content no box");
        require(by_id(r.dom, r.style, "root")->generated.empty(), "the preflight's ::before and ::after make none");
        // The element's state changes what its pseudo-elements match, incrementally too.
        auto doc = el("html", "root", "", {el("div", "d", "d")});
        CompiledStyle compiled(sheet, scene_style_profile(true));
        auto dom = snapshot(doc);
        ComputedStyle out;
        StyleMemo memo;
        compiled.update(dom, nullptr, out, memo, 1);
        const auto before = out.children[0].generated.at(0);
        auto changed = dom;
        changed.children[0].attributes["class"] = "d on";
        changed.revision = changed.children[0].revision = 0;
        compiled.update(changed, &dom, out, memo, 2);
        const auto& after = out.children[0].generated.at(0);
        same(value(after, PropertyId::Color), "#0000ff", "a class on the element restyles its ::after");
        require(after.stamp == 2 && before.stamp == 1, "the restyled box takes the update's stamp");
    }

    // overflow-wrap and word-break (CSS Text 3 §5.2, §5.5) inherit and word-wrap is overflow-wrap's legacy name; order
    // (CSS Display 3 §3.1) does not inherit. None is dropped, in a sheet or an element's style attribute.
    void wrapping_and_order() {
        const std::string sheet = ".p { word-break: break-all; word-wrap: break-word; order: 3 }"
                                  ".q { overflow-wrap: anywhere; word-break: break-word; order: -1 }"
                                  ".r { order: calc(-infinity) }";
        CompiledStyle compiled(sheet, scene_style_profile(true));
        const auto warnings = compiled.take_warnings();
        require(warnings.empty(), "overflow-wrap, word-wrap, word-break and order are not dropped" +
                                      (warnings.empty() ? std::string() : ": " + warnings.front()));
        auto styled = el("div", "s");
        styled.attributes["style"] = "order: 7; overflow-wrap: break-word";
        const auto r = cascade(
            sheet, el("html", "root", "",
                      {el("div", "p", "p", {el("span", "c")}), el("div", "q", "q"), el("div", "r", "r"), styled}));
        same(r.value("p", PropertyId::OverflowWrap), "break-word", "word-wrap sets overflow-wrap");
        same(r.value("c", PropertyId::WordBreak), "break-all", "word-break inherits");
        same(r.value("c", PropertyId::OverflowWrap), "break-word", "overflow-wrap inherits");
        same(r.value("c", PropertyId::Order), "<none>", "order does not inherit");
        same(r.value("q", PropertyId::Order), "-1", "a negative order");
        same(r.value("q", PropertyId::WordBreak), "break-word", "word-break's legacy break-word");
        same(r.value("r", PropertyId::Order), "-1e+07", "calc(-infinity) as an order, a large finite number");
        same(r.value("s", PropertyId::Order), "7", "an order in a style attribute");
        same(r.value("s", PropertyId::OverflowWrap), "break-word", "overflow-wrap in a style attribute");
    }

    // filter (Filter Effects 1): Tailwind's utilities compute to the functions the scene draws (scene_filter), their
    // colors to the forms it reads; the filter utility alone, every function's variable empty, computes to nothing.
    void filters() {
        const std::string chain =
            "filter: var(--tw-blur, ) var(--tw-brightness, ) var(--tw-contrast, ) "
            "var(--tw-grayscale, ) var(--tw-hue-rotate, ) var(--tw-invert, ) var(--tw-saturate, ) "
            "var(--tw-sepia, ) var(--tw-drop-shadow, )";
        const std::string sheet =
            ".blur { --tw-blur: blur(8px); " + chain + " }" +
            ".drop-shadow { --tw-drop-shadow: drop-shadow(0 1px 2px #0000001a) drop-shadow(0 1px 1px #0000000f); " +
            chain + " }" + ".grayscale { --tw-grayscale: grayscale(100%); " + chain + " }" + ".filter { " + chain +
            " }" + ".named { color: blue; filter: drop-shadow(2px 2px 2px red) drop-shadow(1px 1px currentcolor) }" +
            ".cb { filter: url(#cb-deuteranope) }";
        CompiledStyle compiled(sheet, scene_style_profile(true));
        const auto warnings = compiled.take_warnings();
        require(warnings.empty(), "filters are not dropped" + (warnings.empty() ? std::string() : ": " + warnings[0]));
        const auto r =
            cascade(sheet, el("html", "root", "",
                              {el("div", "b", "blur"), el("div", "d", "drop-shadow"), el("div", "g", "grayscale"),
                               el("div", "f", "filter"), el("div", "n", "named"), el("div", "cb", "cb")}));
        const auto functions = [&](const char* id) {
            // A value of nothing but space is none: no value.
            auto value = r.value(id, PropertyId::Filter);
            if (value == "<none>") {
                value = "none";
            }
            // currentcolor is the element's color.
            const auto parsed = scene_filter(value, by_id(r.dom, r.style, id)->values, {});
            require(bool(parsed), std::string("#") + id + "'s filter '" + value +
                                      "' parses: " + (parsed ? "" : parsed.error().message));
            return *parsed;
        };
        const auto b = functions("b");
        require(b.size() == 1 && b[0].kind == paint::FilterOp::Kind::Blur && b[0].blur == 8, "Tailwind's blur");
        const auto d = functions("d");
        require(d.size() == 2 && d[0].kind == paint::FilterOp::Kind::DropShadow && d[0].y == 1 && d[0].blur == 2 &&
                    std::abs(d[0].color[3] - 26.f / 255) < .001f && std::abs(d[1].color[3] - 15.f / 255) < .001f,
                "Tailwind's drop-shadow: two of them, their #rrggbbaa colors computed");
        require(functions("g").size() == 1, "Tailwind's grayscale");
        require(functions("f").empty(), "the filter utility alone: nothing");
        const auto n = functions("n");
        require(n.size() == 2 && n[0].color == paint::Color{1, 0, 0, 1} && n[1].color == paint::Color{0, 0, 1, 1},
                "a named color, and currentcolor computed");
        // The colour-blind preview's url(#id): no color in it (#cb-deuteranope is no hex color).
        same(r.value("cb", PropertyId::Filter), "url(#cb-deuteranope)", "a url() filter");
    }

    // The grid properties (CSS Grid 1) as Tailwind and the CRPG pages write them: track lists as written; the placement
    // shorthands grid-row, grid-column and grid-area expand to their longhands (an omitted line is the custom name
    // before it in its axis, else auto); place-items to align-items and justify-items, place-self to align-self and
    // justify-self. None is dropped by the cascade; a value the layout does not take is the scene's to drop
    // (drop_grid).
    void grids() {
        const std::string sheet =
            ".cols { display: grid; grid-template-columns: repeat(auto-fill, minmax(320px, 1fr)) }"
            ".market { grid-template-columns: auto auto 1fr auto; grid-template-rows: "
            "repeat(2, minmax(0, 1fr)); grid-auto-rows: minmax(30px, auto); grid-auto-flow: "
            "row dense; grid-auto-columns: 40px }"
            ".span { grid-column: span 2 / span 2; grid-row: 2 }"
            ".full { grid-column: 1 / -1 }"
            ".area { grid-area: 1 / 2 / 3 }"
            ".named { grid-area: header }"
            ".place { place-items: center end; place-self: start }";
        CompiledStyle compiled(sheet, scene_style_profile(true));
        const auto warnings = compiled.take_warnings();
        require(warnings.empty(),
                "grid properties are not dropped" + (warnings.empty() ? std::string() : ": " + warnings[0]));
        const auto r =
            cascade(sheet, el("html", "root", "",
                              {el("div", "cols", "cols"), el("div", "market", "market"), el("div", "span", "span"),
                               el("div", "full", "full"), el("div", "area", "area"), el("div", "named", "named"),
                               el("div", "place", "place")}));
        same(r.value("cols", PropertyId::GridTemplateColumns), "repeat(auto-fill, minmax(320px, 1fr))",
             "an automatic repetition");
        same(r.value("market", PropertyId::GridTemplateColumns), "auto auto 1fr auto", "Market's columns");
        same(r.value("market", PropertyId::GridTemplateRows), "repeat(2, minmax(0, 1fr))", "rows");
        same(r.value("market", PropertyId::GridAutoRows), "minmax(30px, auto)", "implicit rows");
        same(r.value("market", PropertyId::GridAutoColumns), "40px", "implicit columns");
        same(r.value("market", PropertyId::GridAutoFlow), "row dense", "the flow");
        same(r.value("span", PropertyId::GridColumnStart), "span 2", "col-span-2's start");
        same(r.value("span", PropertyId::GridColumnEnd), "span 2", "col-span-2's end");
        same(r.value("span", PropertyId::GridRowStart), "2", "a row line");
        same(r.value("span", PropertyId::GridRowEnd), "auto", "an omitted end line that is no name");
        same(r.value("full", PropertyId::GridColumnStart), "1", "col-span-full's start");
        same(r.value("full", PropertyId::GridColumnEnd), "-1", "col-span-full's end");
        same(r.value("area", PropertyId::GridRowStart), "1", "grid-area's row start");
        same(r.value("area", PropertyId::GridColumnStart), "2", "grid-area's column start");
        same(r.value("area", PropertyId::GridRowEnd), "3", "grid-area's row end");
        same(r.value("area", PropertyId::GridColumnEnd), "auto", "grid-area's omitted column end");
        for (const auto id : {PropertyId::GridRowStart, PropertyId::GridColumnStart, PropertyId::GridRowEnd,
                              PropertyId::GridColumnEnd}) {
            same(r.value("named", id), "header", "a named area's every line");
        }
        same(r.value("place", PropertyId::AlignItems), "center", "place-items' first value");
        same(r.value("place", PropertyId::JustifyItems), "end", "place-items' second value");
        same(r.value("place", PropertyId::PlaceItems), "<none>", "place-items expanded");
        same(r.value("place", PropertyId::AlignSelf), "start", "place-self");
        same(r.value("place", PropertyId::JustifySelf), "start", "place-self's justify-self");
        // var() in a placement shorthand is outside the profile: dropped with a note.
        CompiledStyle variable(".v { --s: 2; grid-column: span var(--s) }", scene_style_profile(true));
        const auto noted = variable.take_warnings();
        require(!noted.empty() && noted[0].find("grid-column") != std::string::npos,
                "a placement shorthand with var() is dropped with a note");
    }

    // What the profile cannot take is dropped with a warning; the rest of the sheet and of the rule stays. A strict
    // profile still fails the sheet.
    void drops() {
        const std::string sheet = ".k { column-count: 2; width: 7px }"
                                  ".bad:has(.x) { width: 8px } .ok { height: 9px }"
                                  "@container (min-width: 1px) { .k { width: 1px } }"
                                  "@keyframes spin { to { transform: rotate(360deg) } }"
                                  "@font-face { font-family: X; src: url(x.woff2) format('woff2'), url(\"x.ttf\") }"
                                  "@font-face { font-family: Y }";
        CompiledStyle compiled(sheet, scene_style_profile(true));
        const auto warnings = compiled.take_warnings();
        const auto says = [&](const std::string& part) {
            return std::any_of(warnings.begin(), warnings.end(), [&](const std::string& w) {
                return w.find(part) != std::string::npos;
            });
        };
        require(says("column-count"), "a dropped property is a warning");
        require(says(":has"), "a dropped rule names its selector");
        require(says("@container"), "a dropped at-rule");
        // @font-face defines a family the page loads (view_fonts); one without a source is dropped with a warning.
        require(compiled.font_faces().size() == 1 && compiled.font_faces()[0].family == "X" &&
                    compiled.font_faces()[0].sources.size() == 2 &&
                    compiled.font_faces()[0].sources[0].formats == std::vector<std::string>{"woff2"} &&
                    compiled.font_faces()[0].sources[1].url == "x.ttf",
                "@font-face: its family and its sources, in order");
        require(says("@font-face without a font-family and a src"), "@font-face without a source");
        require(compiled.keyframes().find("@keyframes spin") != std::string::npos, "@keyframes kept for the scene");
        require(compiled.take_warnings().empty(), "warnings are taken once");
        const auto r = cascade(sheet, el("html", "root", "", {el("div", "k", "k"), el("div", "ok", "ok")}));
        same(r.value("k", PropertyId::Width), "7px", "a rule keeps what it can take");
        same(r.value("ok", PropertyId::Height), "9px", "a sheet keeps the rules it can take");
        bool strict_failed{};
        try {
            CompiledStyle strict("@media (min-width:1px){.b{opacity:1}}", scene_style_profile(false));
        } catch (const std::invalid_argument&) {
            strict_failed = true;
        }
        require(strict_failed, "the strict profile still refuses at-rules");
    }
} // namespace

int main() {
    try {
        layers();
        conditions();
        registered_properties();
        colors();
        math_and_logical();
        selectors();
        nesting();
        borders();
        generated();
        wrapping_and_order();
        filters();
        grids();
        drops();
        std::cout << "PASS forgiving CSS: cascade layers, @media/@supports, @property, colors, calc, logical "
                     "properties, Selectors 4, nesting, border-color per side, overflow-wrap, word-break and order, "
                     "filters, grid properties and shorthands, and drops with warnings\n";
        return 0;
    } catch (const std::exception& e) {
        std::cerr << "FAIL: " << e.what() << '\n';
        return 1;
    }
}
