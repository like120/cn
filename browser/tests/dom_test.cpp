#include "test_framework.hpp"
#include "toy/dom/document.hpp"

using namespace toy::dom;

TEST_CASE("dom: build arbitrary-depth tree and verify links") {
    Document doc;
    NodeId html = doc.create_element("HTML");
    NodeId body = doc.create_element("body");
    NodeId div = doc.create_element("Div");
    NodeId text = doc.create_text("Hello ");
    NodeId span = doc.create_element("span");
    NodeId span_text = doc.create_text("World");

    doc.append_child(doc.root(), html);
    doc.append_child(html, body);
    doc.append_child(body, div);
    doc.append_child(div, text);
    doc.append_child(div, span);
    doc.append_child(span, span_text);

    CHECK_EQ(doc.validate(), "");
    CHECK_EQ(doc.tag_name(html), "html");
    CHECK_EQ(doc.tag_name(div), "div");
    CHECK_EQ(doc.child_count(div), size_t{2});
    CHECK_EQ(doc.first_child(div), text);
    CHECK_EQ(doc.last_child(div), span);
    CHECK_EQ(doc.next_sibling(text), span);
    CHECK_EQ(doc.prev_sibling(span), text);
    CHECK_EQ(doc.depth(span_text), size_t{5});
    CHECK(doc.is_ancestor(html, span_text));
    CHECK(!doc.is_ancestor(span, text));
    CHECK_EQ(doc.text_content(div), "Hello World");
}

TEST_CASE("dom: insert_before at front, middle, and self no-op") {
    Document doc;
    NodeId ul = doc.create_element("ul");
    doc.append_child(doc.root(), ul);
    NodeId a = doc.create_element("li");
    NodeId b = doc.create_element("li");
    NodeId c = doc.create_element("li");
    doc.set_attribute(a, "id", "a");
    doc.set_attribute(b, "id", "b");
    doc.set_attribute(c, "id", "c");

    doc.append_child(ul, b);
    doc.insert_before(ul, a, b);
    doc.append_child(ul, c);
    doc.insert_before(ul, a, a);  // self no-op

    std::string order;
    for (NodeId li : doc.children(ul)) order += std::string(doc.element_id(li));
    CHECK_EQ(order, "abc");
    CHECK_EQ(doc.validate(), "");

    // Move existing middle child before first child.
    doc.insert_before(ul, b, a);
    order.clear();
    for (NodeId li : doc.children(ul)) order += std::string(doc.element_id(li));
    CHECK_EQ(order, "bac");
    CHECK_EQ(doc.validate(), "");
}

TEST_CASE("dom: reparenting detaches from old parent automatically") {
    Document doc;
    NodeId p1 = doc.create_element("div");
    NodeId p2 = doc.create_element("div");
    NodeId x = doc.create_element("span");
    NodeId y = doc.create_element("span");
    doc.append_child(doc.root(), p1);
    doc.append_child(doc.root(), p2);
    doc.append_child(p1, x);
    doc.append_child(p1, y);

    doc.append_child(p2, x);
    CHECK_EQ(doc.child_count(p1), size_t{1});
    CHECK_EQ(doc.first_child(p1), y);
    CHECK_EQ(doc.last_child(p1), y);
    CHECK_EQ(doc.parent(x), p2);
    CHECK_EQ(doc.validate(), "");
}

TEST_CASE("dom: invalid insertions are rejected") {
    Document doc;
    NodeId a = doc.create_element("div");
    NodeId b = doc.create_element("div");
    NodeId t = doc.create_text("leaf");
    doc.append_child(doc.root(), a);
    doc.append_child(a, b);

    CHECK_THROWS(doc.append_child(b, a));             // cycle
    CHECK_THROWS(doc.append_child(a, a));             // self cycle
    CHECK_THROWS(doc.append_child(t, b));             // text container
    CHECK_THROWS(doc.append_child(b, doc.root()));    // document insertion
    CHECK_THROWS(doc.node(NodeId{9999, 1}));          // out of bounds
    CHECK_EQ(doc.validate(), "");
}

TEST_CASE("dom: destroy invalidates stale handles across slot reuse") {
    Document doc;
    NodeId parent = doc.create_element("div");
    NodeId victim = doc.create_element("span");
    NodeId leaf = doc.create_text("gone");
    doc.append_child(doc.root(), parent);
    doc.append_child(parent, victim);
    doc.append_child(victim, leaf);
    const size_t before = doc.allocated_node_count();

    doc.destroy(victim);
    CHECK(!doc.is_valid(victim));
    CHECK(!doc.is_valid(leaf));
    CHECK(doc.is_valid(parent));
    CHECK_EQ(doc.allocated_node_count(), before - 2);
    CHECK_EQ(doc.child_count(parent), size_t{0});

    // Allocate two fresh nodes which reuse the freed slots.
    NodeId fresh1 = doc.create_element("p");
    NodeId fresh2 = doc.create_text("new");
    CHECK(doc.is_valid(fresh1));
    CHECK(doc.is_valid(fresh2));
    CHECK(!doc.is_valid(victim));  // stale handle must NOT alias reused slot
    CHECK(!doc.is_valid(leaf));
    CHECK_THROWS(doc.node(victim));
    CHECK_EQ(doc.allocated_node_count(), before);
    CHECK_EQ(doc.validate(), "");
}

TEST_CASE("dom: attributes, id and class token matching") {
    Document doc;
    NodeId el = doc.create_element("DIV");
    doc.set_attribute(el, "ID", "main");
    doc.set_attribute(el, "class", "card  highlighted\twide");
    doc.set_attribute(el, "id", "updated");

    CHECK_EQ(doc.element_id(el), "updated");
    CHECK_EQ(doc.as_element(el)->attributes.size(), size_t{2});  // updated in place
    CHECK(doc.has_class(el, "card"));
    CHECK(doc.has_class(el, "highlighted"));
    CHECK(doc.has_class(el, "wide"));
    CHECK(!doc.has_class(el, "high"));
    CHECK(!doc.has_class(el, ""));

    doc.remove_attribute(el, "CLASS");
    CHECK(!doc.has_class(el, "card"));
    CHECK(!doc.get_attribute(el, "class").has_value());
}

TEST_CASE("dom: textContent ignores comments and set_text_content replaces children") {
    Document doc;
    NodeId div = doc.create_element("div");
    doc.append_child(doc.root(), div);
    doc.append_child(div, doc.create_text("A"));
    doc.append_child(div, doc.create_comment("hidden"));
    NodeId b = doc.create_element("b");
    doc.append_child(b, doc.create_text("B"));
    doc.append_child(div, b);

    CHECK_EQ(doc.text_content(div), "AB");
    doc.set_text_content(div, "replaced");
    CHECK_EQ(doc.child_count(div), size_t{1});
    CHECK_EQ(doc.text_content(div), "replaced");
    doc.set_text_content(div, "");
    CHECK_EQ(doc.child_count(div), size_t{0});
    CHECK_EQ(doc.validate(), "");
}

TEST_CASE("dom: serialize_html escapes text/attrs and respects void & raw-text elements") {
    Document doc;
    NodeId div = doc.create_element("div");
    doc.append_child(doc.root(), div);
    doc.set_attribute(div, "title", "a\"b&c");
    doc.append_child(div, doc.create_text("1 < 2 & 3"));
    doc.append_child(div, doc.create_element("br"));
    NodeId style = doc.create_element("style");
    doc.append_child(style, doc.create_text("a > b { color: red; }"));
    doc.append_child(div, style);

    CHECK_EQ(doc.serialize_html(div),
             "<div title=\"a&quot;b&amp;c\">1 &lt; 2 &amp; 3<br><style>a > b { color: red; }</style></div>");
}

TEST_CASE("dom: 50k-deep tree survives non-recursive traversal and destroy") {
    Document doc;
    NodeId cursor = doc.root();
    constexpr int kDepth = 50'000;
    for (int i = 0; i < kDepth; ++i) {
        NodeId next = (i == kDepth - 1) ? doc.create_text("bottom") : doc.create_element("div");
        doc.append_child(cursor, next);
        cursor = next;
    }
    CHECK_EQ(doc.depth(cursor), size_t{kDepth});
    CHECK_EQ(doc.text_content(doc.root()), "bottom");
    CHECK_EQ(doc.validate(), "");
    doc.destroy(doc.first_child(doc.root()));
    CHECK_EQ(doc.allocated_node_count(), size_t{1});  // only #document remains
}
