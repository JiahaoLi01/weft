#pragma once
#include "dom/node.hpp"
#include "style/values.hpp"
#include <array>
#include <optional>
#include <memory>

namespace weft {
    // Bounded M0 author-style evaluator. All inputs/outputs are owned values. It
    // does not call JS, measure text, run layout, or retain DOM/native resources.
    enum class CssGrammar {
        Tokens,
        Length,
        Number,
        Color,
        Keyword,
        Radius
    };

    struct CssProperty {
        std::string initial;
        bool inherited{};
        CssGrammar grammar{CssGrammar::Tokens};
        std::vector<std::string> keywords;
    };

    struct StyleProfile {
        std::map<std::string, CssProperty> properties;
        std::string ua_stylesheet;
        // Takes the inset shorthand: one value for every side, or one to four (top, right, bottom, left) with
        // four_value_edges.
        bool single_value_inset{};
        bool four_value_edges{}; // Expand margin/padding/border-width before cascade.
        bool flow_shorthands{};  // Corner radii and overflow axes, before cascade.
        bool scene_syntax{};     // Explicit scene profile: escaped selectors, SVG, raw shorthands.
        // CSS as browsers take it (a page loaded with WEFT_PAGE_FORGIVING_CSS): style sheets parsed as CSS Syntax
        // parses them, with @layer (cascade layers), @media and @supports (evaluated: a screen with a fine pointer
        // that hovers, sizes by the viewport), @property (registered custom properties), @keyframes (kept for the
        // scene) and CSS nesting; the selectors of Selectors 4 (SelectorGrammar::modern); logical properties and
        // their shorthands; every <color> and calc() computed to the forms the scene draws. What is outside the
        // profile (a property, a value, a selector, an at-rule) is dropped with a warning (CompiledStyle::
        // take_warnings), as CSS drops what it cannot parse, instead of failing the sheet or the cascade.
        bool forgiving{};
        // Properties a forgiving sheet drops without a warning: hints that have no effect in a scene (font
        // smoothing, tab size...).
        std::vector<std::string> ignored;
        // Prefixes of other engines' properties (-ms-, -moz-), which Chrome drops as unknown too: a forgiving sheet
        // drops them without a warning.
        std::vector<std::string> ignored_prefixes;
    };

    // The custom properties an element's children inherit, as the cascade resolved them (opaque).
    struct StyleEnvironment;

    // The serialized values are immutable. Usually a whole branch inherits one table, also shared by the cascade
    // memo and the scene's expanded styles. nullopt is guaranteed-invalid. An empty string is a valid empty value.
    class CustomProperties {
    public:
        using Map = std::map<std::string, std::optional<std::string>>;

        CustomProperties() = default;

        explicit CustomProperties(std::shared_ptr<const Map> values) : values_(std::move(values)) {
        }

        const Map& values() const {
            static const Map empty;
            return values_ ? *values_ : empty;
        }

        const auto& at(const std::string& key) const {
            return values().at(key);
        }

        auto begin() const {
            return values().begin();
        }

        auto end() const {
            return values().end();
        }

        friend bool operator==(const CustomProperties& a, const CustomProperties& b) {
            return a.values_ == b.values_ || a.values() == b.values();
        }

    private:
        std::shared_ptr<const Map> values_;
    };

    struct ComputedStyle {
        NodeIdentity identity;
        std::string local_name;
        // Sparse values: absent properties use the formatting profile's defaults.
        // Explicit CSS-wide keywords and invalid computed declarations are resolved.
        StyleValues values;
        CustomProperties custom_properties;
        std::vector<std::string> invalid_at_computed_value;
        std::vector<ComputedStyle> children;           // Element children, DOM order.
        std::vector<std::string> specified_properties; // Cascade provenance for animated inheritance.
        // The element's ::before then ::after (local names "::before", "::after"), those whose content makes a box:
        // computed as children of the element from the rules whose subject is that pseudo-element of it. Identities
        // from generated_identity.
        std::vector<ComputedStyle> generated;

        // Bookkeeping of the cascade, not content: == ignores it. stamp is the update (CompiledStyle::update) that last
        // changed the node's own values (its identity, name, values, custom properties or lists), children_stamp the
        // one that last changed which element children it has or their order, and subtree_stamp the latest of either
        // in its subtree. What the node charged against the cascade's bounds, and what its subtree did,
        // which an update charges again for what it keeps without computing it: the node's own token work and output
        // bytes, and its subtree's nodes, token work and output bytes. environment holds the custom properties its
        // children inherit.
        std::uint64_t stamp{};
        std::uint64_t children_stamp{};
        std::uint64_t subtree_stamp{};
        std::size_t own_work{};
        std::size_t own_bytes{};
        std::size_t subtree_nodes{};
        std::size_t subtree_work{};
        std::size_t subtree_bytes{};
        std::shared_ptr<const StyleEnvironment> environment;

        friend bool operator==(const ComputedStyle& a, const ComputedStyle& b) {
            return a.identity == b.identity && a.local_name == b.local_name && a.values == b.values &&
                   a.custom_properties == b.custom_properties &&
                   a.invalid_at_computed_value == b.invalid_at_computed_value && a.children == b.children &&
                   a.specified_properties == b.specified_properties && a.generated == b.generated;
        }
    };
    static_assert(std::is_nothrow_move_constructible_v<ComputedStyle>, "a vector of children moves them when it grows");

    // The pointing devices the media features pointer, any-pointer, hover and any-hover answer from (Media Queries 4,
    // as Chrome answers them): the primary one and every one available, as bits: a mouse (a fine pointer that hovers)
    // and a touch screen (a coarse pointer that does not). The default is a mouse; none at all, a gamepad's.
    struct InputDevices {
        static constexpr unsigned mouse = 1;
        static constexpr unsigned touch = 2;
        unsigned primary = mouse;
        unsigned available = mouse;

        friend bool operator==(const InputDevices&, const InputDevices&) = default;
    };

    ComputedStyle compute_style(const DomSnapshot& root, std::string_view author_stylesheet,
                                const StyleProfile& profile);
    // The same, for a forgiving profile with @media conditions on the viewport (CSS px).
    ComputedStyle compute_style(const DomSnapshot& root, std::string_view author_stylesheet,
                                const StyleProfile& profile, float viewport_width, float viewport_height);

    // Immutable, bounded parsed stylesheet. Each evaluation has independent work
    // counters; results own all values and never retain the input DOM.
    // Optional owner-local bounded value/rule memo. Full evaluation remains
    // available; cached entries carry no DOM/VM references or GPU resources.
    class StyleMemo {
    public:
        StyleMemo();
        ~StyleMemo();
        void clear();
        StyleMemo(const StyleMemo&) = delete;
        StyleMemo& operator=(const StyleMemo&) = delete;

    private:
        struct Impl;
        std::unique_ptr<Impl> impl_;
        friend class CompiledStyle;
    };

    // What a cascade reads from a document: its elements, the attributes some selector or presentation mapping reads,
    // and hover/active where a selector can see them. CompiledStyle::refresh_input keeps it current. Owner value.
    class StyleInput {
    public:
        struct Node {
            NodeIdentity identity;
            int type{};
            std::string local_name;
            std::string namespace_uri;
            AttributeMap attributes;
            bool hovered{};
            bool active{};
            // Focus, and whether the element has content (:empty), where a selector reads them.
            bool focused{};
            bool focus_visible{};
            bool focus_within{};
            bool content{};
            // Text field state where a selector or a rule of a text field's pseudo-elements reads it: the element is a
            // text field, one the user may edit, and one whose placeholder shows.
            bool field{};
            bool writable{};
            bool placeholder{};
            std::vector<Node> children; // Element children, DOM order.
            // The subtree's nodes, which count against the document's node bound.
            std::uint32_t nodes{};
            // The DomSnapshot::revision this node was read from. Bookkeeping, not content: == ignores it.
            std::uint64_t revision{};

            friend bool operator==(const Node& a, const Node& b) {
                return a.identity == b.identity && a.type == b.type && a.local_name == b.local_name &&
                       a.namespace_uri == b.namespace_uri && a.attributes == b.attributes && a.hovered == b.hovered &&
                       a.active == b.active && a.focused == b.focused && a.focus_visible == b.focus_visible &&
                       a.focus_within == b.focus_within && a.content == b.content && a.field == b.field &&
                       a.writable == b.writable && a.placeholder == b.placeholder && a.children == b.children &&
                       a.nodes == b.nodes;
            }
        };

        // The document as last read; null before the first read and after a failed one.
        const Node* root() const {
            return root_ ? &*root_ : nullptr;
        }

    private:
        std::optional<Node> root_;
        std::shared_ptr<const int> binding_; // The CompiledStyle that read it.
        friend class CompiledStyle;
    };

    // An @font-face rule of a forgiving sheet (CSS Fonts 4 §4): the family it defines, its sources in order (a url() with
    // its format() hints, lowercased, or a local() name), its faces' weight (1 to 1000) and style, and its unicode-range
    // as written (empty: every code point).
    struct FontFaceRule {
        struct Source {
            std::string url;
            std::vector<std::string> formats;
            std::string local;
        };

        std::string family;
        std::vector<Source> sources;
        int weight{400};
        bool italic{};
        std::string unicode_range;
    };

#if WEFT_DEVTOOLS
    // What the developer tools read of style sheets (docs/devtools.md). The release build keeps none of it.
    //
    // A declaration as a sheet wrote it: its name, its value without !important and its whole text; whether the engine
    // takes it and why not when it does not; the longhands it stands for (name and value, itself when it is one); and
    // where it is in the text, [start, end).
    struct WrittenDeclaration {
        std::string name;
        std::string value;
        std::string text;
        bool important{};
        bool supported{};
        std::string reason;
        std::vector<std::pair<std::string, std::string>> longhands;
        std::size_t start{};
        std::size_t end{};
    };

    // A style rule as a sheet wrote it, shared by the rules of its selector list: the list (with its nesting resolved),
    // its place in the text, what is between its braces, and its declarations. located is false for declarations gathered
    // from several places (those directly in a nested at-rule), which have no one place.
    struct RuleSource {
        std::string selector;
        bool located{};
        std::size_t selector_start{};
        std::size_t selector_end{};
        std::size_t body_start{};
        std::size_t body_end{};
        std::vector<WrittenDeclaration> declarations;
    };

    // A rule that matches an element: where it is written, the selector of its list that matched, and whether it is the
    // user agent's sheet's.
    struct MatchedRule {
        std::shared_ptr<const RuleSource> source;
        std::string selector;
        bool user_agent{};
    };

    // What a sheet's parser could not take other than a declaration (a selector, an at-rule...), and where.
    struct SheetProblem {
        std::string message;
        std::size_t offset{};
    };
#endif

    class CompiledStyle {
    public:
        CompiledStyle(std::string author_stylesheet, StyleProfile profile);
        ~CompiledStyle();
        CompiledStyle(const CompiledStyle&) = delete;
        CompiledStyle& operator=(const CompiledStyle&) = delete;
        ComputedStyle compute(const DomSnapshot&) const;
        ComputedStyle compute(const DomSnapshot&, StyleMemo&) const;
        // Owner-only in-place derived tree. Unchanged own values avoid copying;
        // quotas and child identity/order checks still apply. Discard on failure.
        // Optional changed_nodes reports changed or reconstructed own output values
        // by generation. Reparenting reconstructs values; sibling reorder alone
        // does not invalidate an unchanged own value.
        // Discard both output and changed_nodes on failure.
        void update(const DomSnapshot&, ComputedStyle&, StyleMemo&,
                    std::vector<NodeIdentity>* changed_nodes = nullptr) const;
        // The same, from `previous`, the document `output` was last updated from (whose update ended without an
        // exception), so the work follows what changed: a subtree whose revision did not move (non-zero, of one node,
        // DomSnapshot::revision) keeps its values without a visit unless its context changed (an ancestor's values,
        // or what a selector reads of an ancestor), and a node only an descendant of which changed keeps its own
        // values. Nodes whose own values change take `stamp` (ComputedStyle::stamp), which must exceed every earlier
        // update's. The bounds are charged as a full update charges them. Null previous: every node is visited.
        void update(const DomSnapshot& dom, const DomSnapshot* previous, ComputedStyle& output, StyleMemo& memo,
                    std::uint64_t stamp, std::vector<NodeIdentity>* changed_nodes = nullptr) const;
        // Makes input describe dom as this cascade reads it and returns whether that changed. A subtree whose
        // revision matches the one input last read is not visited. A document outside the node/depth bounds throws
        // and leaves input as it was; any other failure leaves it empty, so the next read reports a change.
        bool refresh_input(const DomSnapshot& dom, StyleInput& input) const;
        // For a host's full layout-cache key: erase only pseudo state which cannot
        // match a supported selector. Text, scroll, attributes and identities stay.
        void normalize_selector_state(DomSnapshot&) const;

        // A forgiving sheet's warnings since the last take: what it dropped as it was parsed and what cascades dropped
        // since (each text once). Owner thread.
        std::vector<std::string> take_warnings() const;
        // The @keyframes rules of a forgiving sheet, as their text.
        const std::string& keyframes() const;
        // The @font-face rules of a forgiving sheet, in order.
        const std::vector<FontFaceRule>& font_faces() const;
        // The viewport @media conditions read (CSS px) and the input devices they read. True when a condition of the
        // sheet changed its outcome: the next cascade is to start over (without a previous document), as the rules
        // that match changed.
        bool set_viewport(float width, float height, const InputDevices& devices = {});

#if WEFT_DEVTOOLS
        // The sheet as it was given.
        const std::string& source_text() const;
        // The rules that match an element of root under the viewport this cascade last read, lowest in the cascade
        // first: the same selector matching and @media conditions as the cascade. Nothing for a node root does not hold.
        std::vector<MatchedRule> matched_rules(const DomSnapshot& root, NodeIdentity element) const;
        // Every author rule's source once, in the sheet's order.
        std::vector<std::shared_ptr<const RuleSource>> rule_sources() const;
        // The author rules with a declaration the engine does not take that match each element of root: the element
        // and the rule's source, in tree order.
        std::vector<std::pair<NodeIdentity, std::shared_ptr<const RuleSource>>>
        unsupported_matches(const DomSnapshot& root) const;
        // A declaration list (a style attribute, a rule's block) as this sheet's profile takes it: its comments go as
        // a sheet's do, and the places are those of the text given.
        std::vector<WrittenDeclaration> written_declarations(std::string_view text) const;
        const std::vector<SheetProblem>& sheet_problems() const;
#endif

    private:
        struct Impl;
        std::unique_ptr<Impl> impl_;
    };

    // :root matches only an HTML document-element snapshot, never a scoped div.
    // Exact pairing checks are required before passing a computed tree to layout.
    void validate_style_pair(const DomSnapshot& dom, const ComputedStyle& style);
    // The document formatter's property registry and UA sheet.
    StyleProfile document_style_profile();
    // A value with its math functions (calc(), min(), max(), clamp(), parenthesized sums) simplified as CSS Values 4
    // simplifies them, rem at the default font size: a function that reduces to one term is that term, one with terms of
    // several units a canonical calc(). The text as it was when it has none, or one that does not parse.
    std::string simplify_math_text(std::string_view value);
    // Whether a media query list (matchMedia's) holds in a viewport of width × height CSS px with devices, as the
    // forgiving profile evaluates @media: a screen, no preference for reduced motion or contrast, a light color scheme.
    // An unknown media type or feature is false, as in @media.
    bool media_matches(std::string_view query, float width, float height, const InputDevices& devices = {});

    // The shared color subset is #rrggbb, transparent, and legacy comma rgb/rgba
    // numbers. Components/alpha clamp as CSS requires. No color spaces/named colors.
    std::array<float, 4> parse_css_color(std::string_view value);
} // namespace weft
