/*
 * fourty-two/dom.h — Mutable DOM tree parsed from HTML5 (via Gumbo).
 *
 * Gumbo's parse tree is read-only; we convert it immediately into DomNode
 * objects so CSS selector queries, HTML forms, and QuickJS-NG DOM mutations
 * operate on a single live mutable tree.
 */
#pragma once

#include <cstdint>
#include <functional>
#include <memory>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

namespace ft {

enum class NodeType : uint8_t {
    Document,
    DocumentFragment,
    Element,
    Text,
    Comment
};

class DomDocument;

class DomNode : public std::enable_shared_from_this<DomNode> {
public:
    using Ptr = std::shared_ptr<DomNode>;

    uint64_t    uid = 0;
    NodeType    type = NodeType::Element;
    std::string tag;   // lowercase for Element, "#text"/"#document"/"#comment" otherwise
    std::string text;  // Text / Comment data
    std::vector<std::pair<std::string, std::string>> attrs; // lowercase key -> value

    // CSSOM rules inserted via HTMLStyleElement.sheet.insertRule()
    std::vector<std::string> cssom_rules;

    // Live form-control state (synced between UI widgets and JS)
    std::string form_value;
    bool        form_value_dirty = false;
    bool        form_checked = false;
    bool        form_checked_dirty = false;
    int         form_selected_index = -1;

    // Image load state (synced from BrowserTab -> JS HTMLImageElement)
    bool        img_complete = false;
    int         img_natural_w = 0;
    int         img_natural_h = 0;
    std::string img_notified_src;

    // Last rendered viewport-relative layout rect (synced from PageView -> JS getBoundingClientRect)
    float       layout_x = 0.0f;
    float       layout_y = 0.0f;
    float       layout_w = 0.0f;
    float       layout_h = 0.0f;
    bool        has_layout_rect = false;

    DomNode    *parent = nullptr;
    size_t      child_idx = 0; // index in parent->children for O(1) sibling traversal
    DomDocument *owner_doc = nullptr;
    std::vector<Ptr> children;

    bool is_element()  const { return type == NodeType::Element; }
    bool is_text()     const { return type == NodeType::Text; }
    bool is_comment()  const { return type == NodeType::Comment; }
    bool is_doc()      const { return type == NodeType::Document; }
    bool is_fragment() const { return type == NodeType::DocumentFragment; }

    // For <template> elements, lazily holds its DocumentFragment content
    Ptr template_content;
    Ptr get_template_content();

    // Deep or shallow clone
    Ptr clone_node(bool deep) const;

    // Attributes
    bool has_attr(std::string_view name) const;
    std::string get_attr(std::string_view name) const;
    const std::string *find_attr(std::string_view name) const;
    void set_attr(const std::string &name, const std::string &value);
    void remove_attr(std::string_view name);

    std::string id() const { return get_attr("id"); }
    std::string class_name() const { return get_attr("class"); }
    bool has_class(std::string_view cls) const;
    void add_class(const std::string &cls);
    void remove_class(std::string_view cls);
    bool toggle_class(const std::string &cls);

    // Inline style helpers (JS element.style.<prop>)
    std::string get_inline_style(const std::string &css_prop) const;
    void set_inline_style(const std::string &css_prop, const std::string &val);

    // CSSOM stylesheet rule helpers (JS HTMLStyleElement.sheet.insertRule/deleteRule)
    size_t cssom_insert_rule(const std::string &rule, size_t index);
    bool   cssom_delete_rule(size_t index);
    void   cssom_replace_rules(std::vector<std::string> rules);

    // Live form value / checked helpers
    std::string current_value() const;
    void set_current_value(const std::string &v);
    bool current_checked() const;
    void set_current_checked(bool c);

    // Tree mutation
    Ptr append_child(const Ptr &child);
    Ptr insert_before(const Ptr &child, const Ptr &ref);
    Ptr remove_child(const Ptr &child);
    void clear_children();

    // Sibling / element navigation
    DomNode *prev_sibling() const;
    DomNode *next_sibling() const;
    DomNode *first_element_child() const;
    DomNode *last_element_child() const;
    DomNode *prev_element_sibling() const;
    DomNode *next_element_sibling() const;
    bool     contains_node(const DomNode *other) const;
    int      element_index() const; // 1-based among sibling elements
    int      element_sibling_count() const;

    // Text & HTML serialization
    std::string text_content() const;
    void set_text_content(const std::string &s);
    std::string inner_html() const;
    std::string outer_html() const;
    void set_inner_html(const std::string &html);

    // Queries
    DomNode *get_element_by_id(std::string_view id_val) const;
    void get_elements_by_tag_name(std::string_view tag_lower, std::vector<DomNode *> &out) const;
    void get_elements_by_class_name(std::string_view cls, std::vector<DomNode *> &out) const;
    DomNode *query_selector(const std::string &selector) const;
    std::vector<DomNode *> query_selector_all(const std::string &selector) const;

    // Ancestor lookup
    DomNode *closest_tag(std::string_view tag_lower) const;

private:
    void notify_mutated();
    void attach_doc_recursive(DomDocument *doc);
    void reindex_children(size_t start = 0);
};

struct ScriptSpec {
    DomNode    *node = nullptr;
    std::string src;    // empty for inline
    std::string code;   // inline script body
    bool        is_module = false;
    bool        defer = false;
    bool        async_attr = false;
};

class DomDocument {
public:
    DomDocument();

    bool parse_html(const std::string &html);
    std::vector<DomNode::Ptr> parse_fragment(const std::string &html);

    DomNode::Ptr create_element(const std::string &tag);
    DomNode::Ptr create_text_node(const std::string &text);
    DomNode::Ptr create_comment(const std::string &text);
    DomNode::Ptr create_document_fragment();

    DomNode::Ptr root() const { return m_root; }
    DomNode *document_element() const;
    DomNode *head() const;
    DomNode *body() const;

    std::string title() const;
    void set_title(const std::string &t);

    std::string url;
    std::string base_url() const; // respects <base href="..."> if present

    DomNode *find_node(uint64_t uid) const;
    DomNode *get_element_by_id(std::string_view id_val) const {
        return m_root ? m_root->get_element_by_id(id_val) : nullptr;
    }
    DomNode *query_selector(const std::string &sel) const {
        return m_root ? m_root->query_selector(sel) : nullptr;
    }
    std::vector<DomNode *> query_selector_all(const std::string &sel) const {
        return m_root ? m_root->query_selector_all(sel) : std::vector<DomNode *>{};
    }

    // Resource discovery
    std::vector<std::string> collect_stylesheet_urls() const;
    std::vector<std::string> collect_modulepreload_urls() const;
    std::string collect_inline_styles() const;
    std::vector<ScriptSpec> collect_scripts() const;
    std::vector<std::string> collect_import_maps() const;

    // Dirty tracking for JS mutations -> UI re-render
    bool dirty() const { return m_dirty; }
    void mark_dirty();
    void clear_dirty() { m_dirty = false; }
    bool styles_dirty() const { return m_styles_dirty; }
    void mark_styles_dirty() { m_styles_dirty = true; }
    void clear_styles_dirty() { m_styles_dirty = false; }
    bool scripts_dirty() const { return m_scripts_dirty; }
    void mark_scripts_dirty() { m_scripts_dirty = true; }
    void clear_scripts_dirty() { m_scripts_dirty = false; }
    uint64_t mutation_version() const { return m_version; }
    std::function<void()> on_mutate;

    uint64_t alloc_uid() { return ++m_next_uid; }

private:
    DomNode::Ptr m_root;
    uint64_t     m_next_uid = 0;
    bool         m_dirty = false;
    bool         m_styles_dirty = true;
    bool         m_scripts_dirty = true;
    uint64_t     m_version = 0;
    std::string  m_title_override;
};

bool html_is_parseable_safe(const std::string &html);
std::string html_escape(const std::string &s);

} // namespace ft
