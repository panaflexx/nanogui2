/*
 * fourty-two/dom.cpp — Mutable DOM implementation backed by Gumbo HTML5 parser.
 */
#include "dom.h"
#include "css.h"
#include "url.h"

#include "gumbo.h"

#include <algorithm>
#include <cctype>
#include <cstring>

namespace ft {

static std::string to_lower_str(std::string_view sv) {
    std::string out(sv);
    for (char &c : out) c = (char)std::tolower((unsigned char)c);
    return out;
}

static std::string trim_str(std::string_view sv) {
    size_t a = 0;
    while (a < sv.size() && std::isspace((unsigned char)sv[a])) ++a;
    size_t b = sv.size();
    while (b > a && std::isspace((unsigned char)sv[b - 1])) --b;
    return std::string(sv.substr(a, b - a));
}

std::string html_escape(const std::string &s) {
    std::string out;
    out.reserve(s.size() + 16);
    for (char c : s) {
        switch (c) {
            case '&':  out += "&amp;"; break;
            case '<':  out += "&lt;"; break;
            case '>':  out += "&gt;"; break;
            case '"':  out += "&quot;"; break;
            default:   out += c; break;
        }
    }
    return out;
}

bool html_is_parseable_safe(const std::string &html) {
    static constexpr size_t kMaxBytes = 12u * 1024u * 1024u;
    if (html.size() > kMaxBytes)
        return false;
    return true;
}

// ---------------------------------------------------------------------------
// DomNode methods
// ---------------------------------------------------------------------------
void DomNode::notify_mutated() {
    if (owner_doc) {
        if (tag == "style" || tag == "link" || (parent && parent->tag == "style"))
            owner_doc->mark_styles_dirty();
        if (tag == "script" || (parent && parent->tag == "script"))
            owner_doc->mark_scripts_dirty();
        owner_doc->mark_dirty();
    }
}

void DomNode::attach_doc_recursive(DomDocument *doc) {
    owner_doc = doc;
    if (doc) {
        if (uid == 0) uid = doc->alloc_uid();
        if (is_element()) {
            if (tag == "style" || tag == "link") doc->mark_styles_dirty();
            else if (tag == "script") doc->mark_scripts_dirty();
        }
    }
    for (size_t i = 0; i < children.size(); ++i) {
        children[i]->child_idx = i;
        children[i]->attach_doc_recursive(doc);
    }
}

void DomNode::reindex_children(size_t start) {
    for (size_t i = start; i < children.size(); ++i)
        children[i]->child_idx = i;
}

static inline char ascii_lower_ch(char c) {
    return (c >= 'A' && c <= 'Z') ? (char)(c + ('a' - 'A')) : c;
}

const std::string *DomNode::find_attr(std::string_view name) const {
    const size_t n = name.size();
    for (const auto &kv : attrs) {
        if (kv.first.size() != n) continue;
        bool eq = true;
        for (size_t i = 0; i < n; ++i) {
            if (kv.first[i] != ascii_lower_ch(name[i])) { eq = false; break; }
        }
        if (eq) return &kv.second;
    }
    return nullptr;
}

bool DomNode::has_attr(std::string_view name) const {
    return find_attr(name) != nullptr;
}

std::string DomNode::get_attr(std::string_view name) const {
    const std::string *v = find_attr(name);
    return v ? *v : std::string{};
}

void DomNode::set_attr(const std::string &name, const std::string &value) {
    std::string low = to_lower_str(name);
    for (auto &kv : attrs) {
        if (kv.first == low) {
            if (kv.second != value) {
                kv.second = value;
                if (low == "value" && !form_value_dirty) form_value = value;
                if (low == "checked" && !form_checked_dirty) form_checked = true;
                if (low == "src" && tag == "img") {
                    img_complete = false;
                    img_natural_w = 0;
                    img_natural_h = 0;
                    img_notified_src.clear();
                }
                notify_mutated();
            }
            return;
        }
    }
    attrs.emplace_back(low, value);
    if (low == "value" && !form_value_dirty) form_value = value;
    if (low == "checked" && !form_checked_dirty) form_checked = true;
    if (low == "src" && tag == "img") {
        img_complete = false;
        img_natural_w = 0;
        img_natural_h = 0;
        img_notified_src.clear();
    }
    notify_mutated();
}

void DomNode::remove_attr(std::string_view name) {
    std::string low = to_lower_str(name);
    for (auto it = attrs.begin(); it != attrs.end(); ++it) {
        if (it->first == low) {
            attrs.erase(it);
            if (low == "checked" && !form_checked_dirty) form_checked = false;
            if (low == "src" && tag == "img") {
                img_complete = false;
                img_natural_w = 0;
                img_natural_h = 0;
                img_notified_src.clear();
            }
            notify_mutated();
            return;
        }
    }
}

bool DomNode::has_class(std::string_view cls) const {
    if (cls.empty()) return false;
    const std::string *c = find_attr("class");
    if (!c || c->empty()) return false;
    size_t i = 0;
    while (i < c->size()) {
        while (i < c->size() && std::isspace((unsigned char)(*c)[i])) ++i;
        size_t j = i;
        while (j < c->size() && !std::isspace((unsigned char)(*c)[j])) ++j;
        if (j - i == cls.size() && std::memcmp(c->data() + i, cls.data(), cls.size()) == 0)
            return true;
        i = j;
    }
    return false;
}

void DomNode::add_class(const std::string &cls) {
    std::string t = trim_str(cls);
    if (t.empty() || has_class(t)) return;
    std::string cur = get_attr("class");
    if (!cur.empty()) cur += ' ';
    cur += t;
    set_attr("class", cur);
}

void DomNode::remove_class(std::string_view cls) {
    const std::string *c = find_attr("class");
    if (!c || c->empty()) return;
    std::string out;
    size_t i = 0;
    bool removed = false;
    while (i < c->size()) {
        while (i < c->size() && std::isspace((unsigned char)(*c)[i])) ++i;
        size_t j = i;
        while (j < c->size() && !std::isspace((unsigned char)(*c)[j])) ++j;
        if (j > i) {
            std::string_view tok(c->data() + i, j - i);
            if (tok == cls) {
                removed = true;
            } else {
                if (!out.empty()) out += ' ';
                out.append(tok.data(), tok.size());
            }
        }
        i = j;
    }
    if (removed) set_attr("class", out);
}

bool DomNode::toggle_class(const std::string &cls) {
    if (has_class(cls)) {
        remove_class(cls);
        return false;
    }
    add_class(cls);
    return true;
}

// Convert JS camelCase property (backgroundColor) -> CSS kebab-case (background-color)
static std::string camel_to_kebab(const std::string &in) {
    if (in.rfind("--", 0) == 0) return in;
    std::string out;
    out.reserve(in.size() + 4);
    for (char c : in) {
        if (c >= 'A' && c <= 'Z') {
            out += '-';
            out += (char)(c - 'A' + 'a');
        } else {
            out += c;
        }
    }
    return out;
}

std::string DomNode::get_inline_style(const std::string &prop) const {
    std::string target = camel_to_kebab(prop);
    const std::string *st = find_attr("style");
    if (!st) return {};
    size_t i = 0;
    std::string found;
    while (i < st->size()) {
        size_t semi = st->find(';', i);
        std::string decl = (semi == std::string::npos) ? st->substr(i) : st->substr(i, semi - i);
        i = (semi == std::string::npos) ? st->size() : semi + 1;
        size_t col = decl.find(':');
        if (col == std::string::npos) continue;
        std::string k = to_lower_str(trim_str(std::string_view(decl).substr(0, col)));
        if (k == target)
            found = trim_str(std::string_view(decl).substr(col + 1));
    }
    return found;
}

void DomNode::set_inline_style(const std::string &prop, const std::string &val) {
    std::string target = camel_to_kebab(prop);
    std::string cur = get_attr("style");
    std::vector<std::pair<std::string, std::string>> decls;
    size_t i = 0;
    bool updated = false;
    while (i < cur.size()) {
        size_t semi = cur.find(';', i);
        std::string decl = (semi == std::string::npos) ? cur.substr(i) : cur.substr(i, semi - i);
        i = (semi == std::string::npos) ? cur.size() : semi + 1;
        size_t col = decl.find(':');
        if (col == std::string::npos) continue;
        std::string k = to_lower_str(trim_str(std::string_view(decl).substr(0, col)));
        std::string v = trim_str(std::string_view(decl).substr(col + 1));
        if (k.empty()) continue;
        if (k == target) {
            if (!val.empty()) decls.emplace_back(k, val);
            updated = true;
        } else {
            decls.emplace_back(std::move(k), std::move(v));
        }
    }
    if (!updated && !val.empty())
        decls.emplace_back(target, val);
    std::string rebuilt;
    for (const auto &kv : decls) {
        if (!rebuilt.empty()) rebuilt += "; ";
        rebuilt += kv.first + ": " + kv.second;
    }
    set_attr("style", rebuilt);
}

size_t DomNode::cssom_insert_rule(const std::string &rule, size_t index) {
    if (index > cssom_rules.size()) index = cssom_rules.size();
    cssom_rules.insert(cssom_rules.begin() + (ptrdiff_t)index, rule);
    notify_mutated();
    return index;
}

bool DomNode::cssom_delete_rule(size_t index) {
    if (index >= cssom_rules.size()) return false;
    cssom_rules.erase(cssom_rules.begin() + (ptrdiff_t)index);
    notify_mutated();
    return true;
}

void DomNode::cssom_replace_rules(std::vector<std::string> rules) {
    cssom_rules = std::move(rules);
    notify_mutated();
}

std::string DomNode::current_value() const {
    if (form_value_dirty) return form_value;
    if (tag == "textarea") return text_content();
    if (tag == "select") {
        // Return selected <option>'s value/text
        int idx = 0;
        std::string first_val;
        for (const auto &c : children) {
            if (c->is_element() && c->tag == "option") {
                std::string ov = c->has_attr("value") ? c->get_attr("value") : trim_str(c->text_content());
                if (idx == 0) first_val = ov;
                if (form_selected_index >= 0) {
                    if (idx == form_selected_index) return ov;
                } else if (c->has_attr("selected")) {
                    return ov;
                }
                ++idx;
            }
        }
        return first_val;
    }
    return get_attr("value");
}

void DomNode::set_current_value(const std::string &v) {
    if (form_value_dirty && form_value == v) return;
    form_value = v;
    form_value_dirty = true;
    notify_mutated();
}

bool DomNode::current_checked() const {
    if (form_checked_dirty) return form_checked;
    return has_attr("checked");
}

void DomNode::set_current_checked(bool c) {
    if (form_checked_dirty && form_checked == c) return;
    form_checked = c;
    form_checked_dirty = true;
    notify_mutated();
}

DomNode::Ptr DomNode::get_template_content() {
    if (!template_content) {
        template_content = owner_doc ? owner_doc->create_document_fragment()
                                     : std::make_shared<DomNode>();
        template_content->type = NodeType::DocumentFragment;
        template_content->tag = "#document-fragment";
        template_content->owner_doc = owner_doc;
        // Move any parsed children of <template> into its content fragment
        if (!children.empty()) {
            for (auto &c : children) {
                c->parent = template_content.get();
                c->child_idx = template_content->children.size();
                template_content->children.push_back(std::move(c));
            }
            children.clear();
        }
    }
    return template_content;
}

DomNode::Ptr DomNode::clone_node(bool deep) const {
    auto copy = std::make_shared<DomNode>();
    copy->uid = owner_doc ? owner_doc->alloc_uid() : 0;
    copy->type = type;
    copy->tag = tag;
    copy->text = text;
    copy->attrs = attrs;
    copy->cssom_rules = cssom_rules;
    copy->form_value = form_value;
    copy->form_value_dirty = form_value_dirty;
    copy->form_checked = form_checked;
    copy->form_checked_dirty = form_checked_dirty;
    copy->form_selected_index = form_selected_index;
    copy->owner_doc = owner_doc;
    if (deep) {
        copy->children.reserve(children.size());
        for (const auto &c : children) {
            auto cc = c->clone_node(true);
            cc->parent = copy.get();
            cc->child_idx = copy->children.size();
            copy->children.push_back(std::move(cc));
        }
        if (template_content) {
            copy->template_content = template_content->clone_node(true);
        }
    }
    return copy;
}

DomNode::Ptr DomNode::append_child(const Ptr &child) {
    if (!child || child.get() == this) return child;
    if (child->is_fragment()) {
        auto moved = std::move(child->children);
        child->children.clear();
        for (auto &c : moved) {
            c->parent = this;
            c->child_idx = children.size();
            if (owner_doc) c->attach_doc_recursive(owner_doc);
            children.push_back(std::move(c));
        }
        notify_mutated();
        return child;
    }
    if (child->parent) {
        DomNode *old_p = child->parent;
        auto &sibs = old_p->children;
        size_t start = 0;
        if (child->child_idx < sibs.size() && sibs[child->child_idx].get() == child.get()) {
            start = child->child_idx;
            sibs.erase(sibs.begin() + (ptrdiff_t)start);
        } else {
            auto it = std::find(sibs.begin(), sibs.end(), child);
            if (it != sibs.end()) {
                start = (size_t)(it - sibs.begin());
                sibs.erase(it);
            }
        }
        old_p->reindex_children(start);
    }
    child->parent = this;
    child->child_idx = children.size();
    if (owner_doc) child->attach_doc_recursive(owner_doc);
    children.push_back(child);
    notify_mutated();
    return child;
}

DomNode::Ptr DomNode::insert_before(const Ptr &child, const Ptr &ref) {
    if (!ref) return append_child(child);
    if (!child || child.get() == this) return child;
    if (child->is_fragment()) {
        auto moved = std::move(child->children);
        child->children.clear();
        size_t pos = children.size();
        if (ref->parent == this && ref->child_idx < children.size() && children[ref->child_idx].get() == ref.get())
            pos = ref->child_idx;
        else {
            auto it = std::find(children.begin(), children.end(), ref);
            if (it != children.end()) pos = (size_t)(it - children.begin());
        }
        auto it = children.begin() + (ptrdiff_t)pos;
        for (auto &c : moved) {
            c->parent = this;
            if (owner_doc) c->attach_doc_recursive(owner_doc);
            it = children.insert(it, std::move(c));
            ++it;
        }
        reindex_children(pos);
        notify_mutated();
        return child;
    }
    if (child->parent) {
        DomNode *old_p = child->parent;
        auto &sibs = old_p->children;
        size_t start = 0;
        if (child->child_idx < sibs.size() && sibs[child->child_idx].get() == child.get()) {
            start = child->child_idx;
            sibs.erase(sibs.begin() + (ptrdiff_t)start);
        } else {
            auto it = std::find(sibs.begin(), sibs.end(), child);
            if (it != sibs.end()) {
                start = (size_t)(it - sibs.begin());
                sibs.erase(it);
            }
        }
        old_p->reindex_children(start);
    }
    size_t pos = children.size();
    if (ref->parent == this && ref->child_idx < children.size() && children[ref->child_idx].get() == ref.get())
        pos = ref->child_idx;
    else {
        auto it = std::find(children.begin(), children.end(), ref);
        if (it != children.end()) pos = (size_t)(it - children.begin());
    }
    child->parent = this;
    if (owner_doc) child->attach_doc_recursive(owner_doc);
    if (pos >= children.size()) {
        child->child_idx = children.size();
        children.push_back(child);
    } else {
        children.insert(children.begin() + (ptrdiff_t)pos, child);
        reindex_children(pos);
    }
    notify_mutated();
    return child;
}

DomNode::Ptr DomNode::remove_child(const Ptr &child) {
    if (!child) return nullptr;
    size_t idx = children.size();
    if (child->child_idx < children.size() && children[child->child_idx].get() == child.get()) {
        idx = child->child_idx;
    } else {
        auto it = std::find(children.begin(), children.end(), child);
        if (it == children.end()) return nullptr;
        idx = (size_t)(it - children.begin());
    }
    Ptr out = children[idx];
    children.erase(children.begin() + (ptrdiff_t)idx);
    reindex_children(idx);
    out->parent = nullptr;
    out->child_idx = 0;
    if (owner_doc && out->is_element() && (out->tag == "style" || out->tag == "link"))
        owner_doc->mark_styles_dirty();
    notify_mutated();
    return out;
}

void DomNode::clear_children() {
    if (children.empty()) return;
    for (auto &c : children) { c->parent = nullptr; c->child_idx = 0; }
    children.clear();
    notify_mutated();
}

static size_t resolve_child_index(const DomNode *node) {
    const auto &sibs = node->parent->children;
    if (node->child_idx < sibs.size() && sibs[node->child_idx].get() == node)
        return node->child_idx;
    for (size_t i = 0; i < sibs.size(); ++i)
        if (sibs[i].get() == node) return i;
    return sibs.size();
}

DomNode *DomNode::prev_sibling() const {
    if (!parent) return nullptr;
    size_t i = resolve_child_index(this);
    return (i > 0 && i < parent->children.size()) ? parent->children[i - 1].get() : nullptr;
}

DomNode *DomNode::next_sibling() const {
    if (!parent) return nullptr;
    size_t i = resolve_child_index(this);
    return (i + 1 < parent->children.size()) ? parent->children[i + 1].get() : nullptr;
}

bool DomNode::contains_node(const DomNode *other) const {
    for (const DomNode *cur = other; cur; cur = cur->parent)
        if (cur == this) return true;
    return false;
}

DomNode *DomNode::first_element_child() const {
    for (const auto &c : children)
        if (c->is_element()) return c.get();
    return nullptr;
}

DomNode *DomNode::last_element_child() const {
    for (auto it = children.rbegin(); it != children.rend(); ++it)
        if ((*it)->is_element()) return it->get();
    return nullptr;
}

DomNode *DomNode::prev_element_sibling() const {
    if (!parent) return nullptr;
    const auto &sibs = parent->children;
    size_t i = resolve_child_index(this);
    if (i >= sibs.size()) return nullptr;
    for (size_t j = i; j > 0; --j)
        if (sibs[j - 1]->is_element()) return sibs[j - 1].get();
    return nullptr;
}

DomNode *DomNode::next_element_sibling() const {
    if (!parent) return nullptr;
    const auto &sibs = parent->children;
    size_t i = resolve_child_index(this);
    if (i >= sibs.size()) return nullptr;
    for (size_t j = i + 1; j < sibs.size(); ++j)
        if (sibs[j]->is_element()) return sibs[j].get();
    return nullptr;
}

int DomNode::element_index() const {
    if (!parent) return 1;
    int idx = 0;
    for (const auto &c : parent->children) {
        if (!c->is_element()) continue;
        ++idx;
        if (c.get() == this) return idx;
    }
    return 0;
}

int DomNode::element_sibling_count() const {
    if (!parent) return 1;
    int n = 0;
    for (const auto &c : parent->children)
        if (c->is_element()) ++n;
    return n;
}

static void collect_text_rec(const DomNode *n, std::string &out) {
    if (n->is_text()) {
        out += n->text;
        return;
    }
    for (const auto &c : n->children)
        collect_text_rec(c.get(), out);
}

std::string DomNode::text_content() const {
    if (is_text()) return text;
    std::string out;
    collect_text_rec(this, out);
    return out;
}

void DomNode::set_text_content(const std::string &s) {
    if (is_text()) {
        if (text != s) {
            text = s;
            notify_mutated();
        }
        return;
    }
    if (children.size() == 1 && children[0]->is_text()) {
        if (s.empty()) {
            children[0]->parent = nullptr;
            children[0]->child_idx = 0;
            children.clear();
            notify_mutated();
        } else if (children[0]->text != s) {
            children[0]->text = s;
            notify_mutated();
        }
        return;
    }
    if (children.empty() && s.empty()) return;
    for (auto &c : children) { c->parent = nullptr; c->child_idx = 0; }
    children.clear();
    if (!s.empty()) {
        auto tn = owner_doc ? owner_doc->create_text_node(s) : std::make_shared<DomNode>();
        tn->type = NodeType::Text;
        tn->tag = "#text";
        tn->text = s;
        tn->parent = this;
        tn->child_idx = 0;
        children.push_back(std::move(tn));
    }
    notify_mutated();
}

static bool is_void_tag(const std::string &t) {
    return t == "area" || t == "base" || t == "br" || t == "col" ||
           t == "embed" || t == "hr" || t == "img" || t == "input" ||
           t == "link" || t == "meta" || t == "param" || t == "source" ||
           t == "track" || t == "wbr";
}

static void serialize_node(const DomNode *n, std::string &out) {
    if (n->type == NodeType::Text) {
        out += html_escape(n->text);
        return;
    }
    if (n->type == NodeType::Comment) {
        out += "<!--" + n->text + "-->";
        return;
    }
    if (n->type == NodeType::Document) {
        for (const auto &c : n->children) serialize_node(c.get(), out);
        return;
    }
    out += '<' + n->tag;
    for (const auto &kv : n->attrs) {
        out += ' ' + kv.first + "=\"" + html_escape(kv.second) + '"';
    }
    out += '>';
    if (!is_void_tag(n->tag)) {
        for (const auto &c : n->children) serialize_node(c.get(), out);
        out += "</" + n->tag + '>';
    }
}

std::string DomNode::inner_html() const {
    std::string out;
    for (const auto &c : children) serialize_node(c.get(), out);
    return out;
}

std::string DomNode::outer_html() const {
    std::string out;
    serialize_node(this, out);
    return out;
}

void DomNode::set_inner_html(const std::string &html) {
    if (tag == "style" || tag == "script") {
        set_text_content(html);
        return;
    }
    if (tag == "template") {
        auto frag = get_template_content();
        frag->clear_children();
        if (owner_doc && !html.empty()) {
            auto nodes = owner_doc->parse_fragment(html);
            for (auto &node : nodes) {
                node->parent = frag.get();
                node->attach_doc_recursive(owner_doc);
                frag->children.push_back(std::move(node));
            }
        }
        notify_mutated();
        return;
    }
    if (children.empty() && html.empty()) return;
    for (auto &c : children) { c->parent = nullptr; c->child_idx = 0; }
    children.clear();
    if (owner_doc && !html.empty()) {
        auto frag = owner_doc->parse_fragment(html);
        children.reserve(frag.size());
        for (auto &node : frag) {
            node->parent = this;
            node->child_idx = children.size();
            node->attach_doc_recursive(owner_doc);
            children.push_back(std::move(node));
        }
    }
    notify_mutated();
}

DomNode *DomNode::get_element_by_id(std::string_view id_val) const {
    if (is_element()) {
        const std::string *v = find_attr("id");
        if (v && *v == id_val) return const_cast<DomNode *>(this);
    }
    for (const auto &c : children) {
        if (DomNode *hit = c->get_element_by_id(id_val))
            return hit;
    }
    return nullptr;
}

void DomNode::get_elements_by_tag_name(std::string_view tag_lower,
                                       std::vector<DomNode *> &out) const {
    bool wild = (tag_lower == "*");
    for (const auto &c : children) {
        if (c->is_element() && (wild || c->tag == tag_lower))
            out.push_back(c.get());
        c->get_elements_by_tag_name(tag_lower, out);
    }
}

void DomNode::get_elements_by_class_name(std::string_view cls,
                                         std::vector<DomNode *> &out) const {
    for (const auto &c : children) {
        if (c->is_element() && c->has_class(cls))
            out.push_back(c.get());
        c->get_elements_by_class_name(cls, out);
    }
}

DomNode *DomNode::query_selector(const std::string &selector) const {
    return css_query_selector(const_cast<DomNode *>(this), selector);
}

std::vector<DomNode *> DomNode::query_selector_all(const std::string &selector) const {
    return css_query_selector_all(const_cast<DomNode *>(this), selector);
}

DomNode *DomNode::closest_tag(std::string_view tag_lower) const {
    for (const DomNode *p = this; p; p = p->parent) {
        if (p->is_element() && p->tag == tag_lower)
            return const_cast<DomNode *>(p);
    }
    return nullptr;
}

// ---------------------------------------------------------------------------
// Gumbo -> DomNode conversion
// ---------------------------------------------------------------------------
static DomNode::Ptr convert_gumbo(GumboNode *gn, DomDocument *doc, int depth) {
    if (!gn || depth > 256) return nullptr;
    switch (gn->type) {
        case GUMBO_NODE_DOCUMENT: {
            auto n = std::make_shared<DomNode>();
            n->uid = doc->alloc_uid();
            n->type = NodeType::Document;
            n->tag = "#document";
            n->owner_doc = doc;
            for (unsigned i = 0; i < gn->v.document.children.length; ++i) {
                auto c = convert_gumbo((GumboNode *)gn->v.document.children.data[i], doc, depth + 1);
                if (c) { c->parent = n.get(); c->child_idx = n->children.size(); n->children.push_back(std::move(c)); }
            }
            return n;
        }
        case GUMBO_NODE_ELEMENT: {
            GumboElement *el = &gn->v.element;
            auto n = std::make_shared<DomNode>();
            n->uid = doc->alloc_uid();
            n->type = NodeType::Element;
            n->owner_doc = doc;
            const char *tname = gumbo_normalized_tagname(el->tag);
            if (tname && *tname) {
                n->tag = to_lower_str(tname);
            } else if (el->original_tag.data && el->original_tag.length > 0) {
                GumboStringPiece sp = el->original_tag;
                gumbo_tag_from_original_text(&sp);
                n->tag = to_lower_str(std::string_view(sp.data, sp.length));
            } else {
                n->tag = "div";
            }
            n->attrs.reserve(el->attributes.length);
            for (unsigned i = 0; i < el->attributes.length; ++i) {
                auto *a = (GumboAttribute *)el->attributes.data[i];
                if (!a || !a->name) continue;
                std::string k = to_lower_str(a->name);
                std::string v = a->value ? a->value : "";
                n->attrs.emplace_back(std::move(k), std::move(v));
            }
            n->children.reserve(el->children.length);
            for (unsigned i = 0; i < el->children.length; ++i) {
                auto c = convert_gumbo((GumboNode *)el->children.data[i], doc, depth + 1);
                if (c) { c->parent = n.get(); c->child_idx = n->children.size(); n->children.push_back(std::move(c)); }
            }
            return n;
        }
        case GUMBO_NODE_TEXT:
        case GUMBO_NODE_WHITESPACE:
        case GUMBO_NODE_CDATA: {
            if (!gn->v.text.text || !gn->v.text.text[0]) return nullptr;
            auto n = std::make_shared<DomNode>();
            n->uid = doc->alloc_uid();
            n->type = NodeType::Text;
            n->tag = "#text";
            n->owner_doc = doc;
            n->text = gn->v.text.text;
            return n;
        }
        case GUMBO_NODE_COMMENT: {
            auto n = std::make_shared<DomNode>();
            n->uid = doc->alloc_uid();
            n->type = NodeType::Comment;
            n->tag = "#comment";
            n->owner_doc = doc;
            n->text = gn->v.text.text ? gn->v.text.text : "";
            return n;
        }
        default:
            return nullptr;
    }
}

// ---------------------------------------------------------------------------
// DomDocument
// ---------------------------------------------------------------------------
DomDocument::DomDocument() {
    m_root = std::make_shared<DomNode>();
    m_root->uid = alloc_uid();
    m_root->type = NodeType::Document;
    m_root->tag = "#document";
    m_root->owner_doc = this;
}

bool DomDocument::parse_html(const std::string &html) {
    if (!html_is_parseable_safe(html))
        return false;
    m_title_override.clear();
    GumboOutput *out = gumbo_parse_with_options(&kGumboDefaultOptions, html.data(), html.size());
    if (!out) return false;
    m_root = convert_gumbo(out->document, this, 0);
    gumbo_destroy_output(&kGumboDefaultOptions, out);
    if (!m_root) {
        m_root = std::make_shared<DomNode>();
        m_root->uid = alloc_uid();
        m_root->type = NodeType::Document;
        m_root->tag = "#document";
        m_root->owner_doc = this;
    }
    m_dirty = false;
    m_styles_dirty = true;
    m_scripts_dirty = true;
    ++m_version;
    return true;
}

std::vector<DomNode::Ptr> DomDocument::parse_fragment(const std::string &html) {
    std::vector<DomNode::Ptr> result;
    if (html.empty()) return result;
    std::string wrapped = "<!doctype html><html><body>" + html + "</body></html>";
    GumboOutput *out = gumbo_parse_with_options(&kGumboDefaultOptions, wrapped.data(), wrapped.size());
    if (!out) return result;
    auto doc_root = convert_gumbo(out->document, this, 0);
    gumbo_destroy_output(&kGumboDefaultOptions, out);
    if (!doc_root) return result;
    // Locate <body>
    DomNode *body_el = nullptr;
    for (auto &c : doc_root->children) {
        if (c->is_element() && c->tag == "html") {
            for (auto &hc : c->children)
                if (hc->is_element() && hc->tag == "body") { body_el = hc.get(); break; }
        }
    }
    if (body_el) {
        for (auto &c : body_el->children) {
            c->parent = nullptr;
            result.push_back(std::move(c));
        }
    }
    return result;
}

DomNode::Ptr DomDocument::create_element(const std::string &tag) {
    auto n = std::make_shared<DomNode>();
    n->uid = alloc_uid();
    n->type = NodeType::Element;
    n->tag = to_lower_str(tag);
    n->owner_doc = this;
    return n;
}

DomNode::Ptr DomDocument::create_text_node(const std::string &text) {
    auto n = std::make_shared<DomNode>();
    n->uid = alloc_uid();
    n->type = NodeType::Text;
    n->tag = "#text";
    n->text = text;
    n->owner_doc = this;
    return n;
}

DomNode::Ptr DomDocument::create_comment(const std::string &text) {
    auto n = std::make_shared<DomNode>();
    n->uid = alloc_uid();
    n->type = NodeType::Comment;
    n->tag = "#comment";
    n->text = text;
    n->owner_doc = this;
    return n;
}

DomNode::Ptr DomDocument::create_document_fragment() {
    auto n = std::make_shared<DomNode>();
    n->uid = alloc_uid();
    n->type = NodeType::DocumentFragment;
    n->tag = "#document-fragment";
    n->owner_doc = this;
    return n;
}

DomNode *DomDocument::document_element() const {
    if (!m_root) return nullptr;
    for (const auto &c : m_root->children)
        if (c->is_element()) return c.get();
    return nullptr;
}

DomNode *DomDocument::head() const {
    DomNode *html = document_element();
    if (!html) return nullptr;
    for (const auto &c : html->children)
        if (c->is_element() && c->tag == "head") return c.get();
    return nullptr;
}

DomNode *DomDocument::body() const {
    DomNode *html = document_element();
    if (!html) return nullptr;
    for (const auto &c : html->children)
        if (c->is_element() && c->tag == "body") return c.get();
    return html;
}

std::string DomDocument::title() const {
    if (!m_title_override.empty()) return m_title_override;
    DomNode *h = head();
    if (h) {
        for (const auto &c : h->children) {
            if (c->is_element() && c->tag == "title")
                return trim_str(c->text_content());
        }
    }
    return {};
}

void DomDocument::set_title(const std::string &t) {
    m_title_override = t;
    DomNode *h = head();
    if (h) {
        for (auto &c : h->children) {
            if (c->is_element() && c->tag == "title") {
                c->set_text_content(t);
                return;
            }
        }
    }
    mark_dirty();
}

std::string DomDocument::base_url() const {
    DomNode *h = head();
    if (h) {
        for (const auto &c : h->children) {
            if (c->is_element() && c->tag == "base") {
                std::string href = c->get_attr("href");
                if (!href.empty())
                    return resolve_url(url, href);
            }
        }
    }
    return url;
}

static DomNode *find_uid_rec(DomNode *n, uint64_t uid) {
    if (!n) return nullptr;
    if (n->uid == uid) return n;
    for (auto &c : n->children) {
        if (DomNode *hit = find_uid_rec(c.get(), uid))
            return hit;
    }
    return nullptr;
}

DomNode *DomDocument::find_node(uint64_t uid) const {
    return find_uid_rec(m_root.get(), uid);
}

void DomDocument::mark_dirty() {
    m_dirty = true;
    ++m_version;
    if (on_mutate) on_mutate();
}

static void collect_links_rec(const DomNode *n, const std::string &base,
                              std::vector<std::string> &out) {
    if (!n) return;
    if (n->is_element() && (n->tag == "noscript" || n->tag == "template")) return;
    if (n->is_element() && n->tag == "link") {
        std::string rel = to_lower_str(n->get_attr("rel"));
        std::string href = trim_str(n->get_attr("href"));
        if (!href.empty() && rel.find("stylesheet") != std::string::npos) {
            std::string media = to_lower_str(n->get_attr("media"));
            if (media.empty() || media == "all" || media.find("screen") != std::string::npos)
                out.push_back(resolve_url(base, href));
        }
    }
    for (const auto &c : n->children)
        collect_links_rec(c.get(), base, out);
}

std::vector<std::string> DomDocument::collect_stylesheet_urls() const {
    std::vector<std::string> out;
    collect_links_rec(m_root.get(), base_url(), out);
    return out;
}

static void collect_modulepreloads_rec(const DomNode *n, const std::string &base,
                                       std::vector<std::string> &out) {
    if (!n) return;
    if (n->is_element() && n->tag == "link") {
        std::string rel = to_lower_str(n->get_attr("rel"));
        std::string as = to_lower_str(n->get_attr("as"));
        if (rel == "modulepreload" || (rel == "preload" && as == "script")) {
            std::string href = n->get_attr("href");
            if (!href.empty())
                out.push_back(resolve_url(base, href));
        }
    }
    for (const auto &c : n->children)
        collect_modulepreloads_rec(c.get(), base, out);
}

std::vector<std::string> DomDocument::collect_modulepreload_urls() const {
    std::vector<std::string> out;
    collect_modulepreloads_rec(m_root.get(), base_url(), out);
    return out;
}

static void collect_styles_rec(const DomNode *n, std::string &out) {
    if (!n) return;
    if (n->is_element() && (n->tag == "noscript" || n->tag == "template")) return;
    if (n->is_element() && n->tag == "style") {
        std::string media = to_lower_str(n->get_attr("media"));
        if (media.empty() || media == "all" || media.find("screen") != std::string::npos) {
            std::string txt = n->text_content();
            if (!txt.empty()) {
                out += txt;
                out += '\n';
            }
            for (const std::string &r : n->cssom_rules) {
                out += r;
                out += '\n';
            }
        }
        return;
    }
    for (const auto &c : n->children)
        collect_styles_rec(c.get(), out);
}

std::string DomDocument::collect_inline_styles() const {
    std::string out;
    collect_styles_rec(m_root.get(), out);
    return out;
}

static void collect_scripts_rec(DomNode *n, const std::string &base,
                                std::vector<ScriptSpec> &out) {
    if (!n) return;
    if (n->is_element() && (n->tag == "noscript" || n->tag == "template")) return;
    if (n->is_element() && n->tag == "script") {
        std::string type = to_lower_str(trim_str(n->get_attr("type")));
        bool is_module = (type == "module");
        // HTML Living Standard: ES-module-capable browsers must not execute classic <script nomodule>
        if (!is_module && n->has_attr("nomodule"))
            return;
        bool ok_type = type.empty() || type == "text/javascript" ||
                       type == "application/javascript" || is_module ||
                       type == "application/ecmascript" || type == "text/ecmascript";
        if (ok_type) {
            ScriptSpec s;
            s.node = n;
            s.is_module = is_module;
            s.defer = n->has_attr("defer");
            s.async_attr = n->has_attr("async");
            std::string src = trim_str(n->get_attr("src"));
            if (!src.empty())
                s.src = resolve_url(base, src);
            else
                s.code = n->text_content();
            out.push_back(std::move(s));
        }
        return;
    }
    for (auto &c : n->children)
        collect_scripts_rec(c.get(), base, out);
}

std::vector<ScriptSpec> DomDocument::collect_scripts() const {
    std::vector<ScriptSpec> out;
    collect_scripts_rec(m_root.get(), base_url(), out);
    return out;
}

static void collect_import_maps_rec(const DomNode *n, std::vector<std::string> &out) {
    if (!n) return;
    if (n->is_element() && (n->tag == "noscript" || n->tag == "template")) return;
    if (n->is_element() && n->tag == "script") {
        std::string type = to_lower_str(trim_str(n->get_attr("type")));
        if (type == "importmap") {
            std::string body = trim_str(n->text_content());
            if (!body.empty()) out.push_back(std::move(body));
        }
        return;
    }
    for (const auto &c : n->children)
        collect_import_maps_rec(c.get(), out);
}

std::vector<std::string> DomDocument::collect_import_maps() const {
    std::vector<std::string> out;
    collect_import_maps_rec(m_root.get(), out);
    return out;
}

} // namespace ft
