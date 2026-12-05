#include <optional>
#include <string>
#include <string_view>
#include <vector>

#include "test_framework.hpp"
#include "toy/html/entities.hpp"
#include "toy/html/parser.hpp"

using namespace toy::dom;
using namespace toy::html;

namespace {

NodeId find_tag(const Document& doc, std::string_view tag, size_t nth = 0) {
    size_t seen = 0;
    for (NodeId id : doc.descendants(doc.root())) {
        if (doc.tag_name(id) == tag && seen++ == nth) return id;
    }
    return kNullNode;
}

NodeId body_of(const Document& doc) { return find_tag(doc, "body"); }

std::vector<NodeId> all_tags(const Document& doc, std::string_view tag) {
    std::vector<NodeId> out;
    for (NodeId id : doc.descendants(doc.root())) {
        if (doc.tag_name(id) == tag) out.push_back(id);
    }
    return out;
}

}  // namespace

TEST_CASE("html: entities numeric, hex, C1 mapping, surrogates, attribute legacy rule") {
    size_t eaten = 0;
    CHECK_EQ(consume_character_reference("amp;", false, eaten), "&");
    CHECK_EQ(eaten, size_t{4});
    CHECK_EQ(consume_character_reference("#65;", false, eaten), "A");
    CHECK_EQ(eaten, size_t{4});
    CHECK_EQ(consume_character_reference("#x1F600;", false, eaten), "\xF0\x9F\x98\x80");
    CHECK_EQ(consume_character_reference("#x80;", false, eaten), "€");
    CHECK_EQ(consume_character_reference("#xD800;", false, eaten), "\xEF\xBF\xBD");
    CHECK_EQ(consume_character_reference("#0;", false, eaten), "\xEF\xBF\xBD");
    CHECK_EQ(consume_character_reference("notin;", false, eaten), "∉");
    CHECK_EQ(consume_character_reference("notit;", false, eaten), "¬");
    // In attributes, legacy semicolon-less refs before alnum or '=' stay literal.
    CHECK_EQ(consume_character_reference("not=1", true, eaten), "");
    CHECK_EQ(eaten, size_t{0});
    CHECK_EQ(consume_character_reference("amp=1", false, eaten), "&");
}

TEST_CASE("html: implies html/head/body and routes metadata into head") {
    Document doc = parse_html(
        "<!doctype html><title>T</title><meta charset=utf-8>"
        "<link rel=stylesheet href=a.css><p>Hello</p>");
    CHECK_EQ(doc.validate(), "");
    NodeId html = find_tag(doc, "html");
    NodeId head = find_tag(doc, "head");
    NodeId body = body_of(doc);
    CHECK_EQ(doc.parent(head), html);
    CHECK_EQ(doc.parent(body), html);
    CHECK_EQ(doc.parent(find_tag(doc, "title")), head);
    CHECK_EQ(doc.parent(find_tag(doc, "meta")), head);
    CHECK_EQ(doc.parent(find_tag(doc, "link")), head);
    CHECK_EQ(doc.parent(find_tag(doc, "p")), body);
    CHECK_EQ(doc.text_content(find_tag(doc, "title")), "T");
}

TEST_CASE("html: attribute quoting, boolean attrs, case folding, duplicate first-wins") {
    Document doc = parse_html(
        "<!doctype html><DIV ID=Main class='a b' data-x=\"1&amp;2\" disabled "
        "id=second data-y=plain&amp=ok>");
    NodeId div = find_tag(doc, "div");
    CHECK(div);
    CHECK_EQ(doc.get_attribute(div, "id").value(), "Main");
    CHECK_EQ(doc.get_attribute(div, "class").value(), "a b");
    CHECK_EQ(doc.get_attribute(div, "data-x").value(), "1&2");
    CHECK_EQ(doc.get_attribute(div, "disabled").value(), "");
    // In attributes, legacy semicolon-less "&amp" before '=' stays literal (§13.2.5.73).
    CHECK_EQ(doc.get_attribute(div, "data-y").value(), "plain&amp=ok");
    CHECK_EQ(doc.as_element(div)->attributes.size(), size_t{5});
}

TEST_CASE("html: void elements self-close while non-void self-closing slash is ignored") {
    Document doc = parse_html("<!doctype html><p>a<br>b<img src=x.png/>c<input disabled>d</p>"
                              "<div/>inside</div>outside");
    NodeId p = find_tag(doc, "p");
    CHECK_EQ(doc.text_content(p), "abcd");
    CHECK_EQ(doc.child_count(find_tag(doc, "br")), size_t{0});
    CHECK_EQ(doc.child_count(find_tag(doc, "img")), size_t{0});
    // Per HTML5 §13.1.2, non-void <div/> ignores the trailing slash, so "inside"
    // becomes a child of <div>, while text after </div> belongs to <body>.
    CHECK_EQ(doc.text_content(find_tag(doc, "div")), "inside");
    CHECK_EQ(doc.text_content(body_of(doc)), "abcdinsideoutside");
}

TEST_CASE("html: raw text style/script vs RCDATA title/textarea") {
    Document doc = parse_html(
        "<!doctype html><style>a > b { content: '<div>&amp;</stylex>'; }</style>"
        "<script>if (a < b && c > d) { x = '</scr' + 'ipt>'; }</script>"
        "<textarea>\n&lt;b&gt; &amp; text</textarea>");
    CHECK_EQ(doc.validate(), "");
    CHECK_EQ(doc.text_content(find_tag(doc, "style")),
             "a > b { content: '<div>&amp;</stylex>'; }");
    CHECK_EQ(doc.text_content(find_tag(doc, "script")),
             "if (a < b && c > d) { x = '</scr' + 'ipt>'; }");
    CHECK_EQ(doc.text_content(find_tag(doc, "textarea")), "<b> & text");
    CHECK_EQ(find_tag(doc, "div"), kNullNode);  // '<div>' inside style was NOT parsed
}

TEST_CASE("html: pre/textarea strip one leading newline") {
    Document doc = parse_html("<!doctype html><pre>\nline1\n\nline2</pre><pre>\n\nkeep</pre>");
    CHECK_EQ(doc.text_content(find_tag(doc, "pre", 0)), "line1\n\nline2");
    CHECK_EQ(doc.text_content(find_tag(doc, "pre", 1)), "\nkeep");
}

TEST_CASE("html: implicit <p> closing and stray </p> recovery") {
    Document doc = parse_html("<!doctype html><p>one<div>two</div><p>three<p>four</p>stray</p>");
    CHECK_EQ(doc.validate(), "");
    const auto ps = all_tags(doc, "p");
    CHECK_EQ(ps.size(), size_t{4});
    CHECK_EQ(doc.text_content(ps[0]), "one");
    CHECK_EQ(doc.text_content(ps[1]), "three");
    CHECK_EQ(doc.text_content(ps[2]), "four");
    CHECK_EQ(doc.text_content(ps[3]), "");
    CHECK_EQ(doc.parent(find_tag(doc, "div")), body_of(doc));
    CHECK_EQ(doc.text_content(body_of(doc)), "onetwothreefourstray");
}

TEST_CASE("html: implicit <li> closing with nested lists") {
    Document doc = parse_html(
        "<!doctype html><ul><li>one<li>two<ul><li>inner1<li>inner2</ul><li>three</ul>");
    CHECK_EQ(doc.validate(), "");
    const auto outer = find_tag(doc, "ul", 0);
    CHECK_EQ(doc.child_count(outer), size_t{3});
    const auto lis = all_tags(doc, "li");
    CHECK_EQ(lis.size(), size_t{5});
    CHECK_EQ(doc.text_content(lis[0]), "one");
    CHECK_EQ(doc.parent(find_tag(doc, "ul", 1)), lis[1]);
    CHECK_EQ(doc.text_content(lis[4]), "three");
}

TEST_CASE("html: misnested formatting elements <b><i></b></i> reconstruct correctly") {
    Document doc = parse_html("<!doctype html><b>bold <i>both</b> italic</i>");
    CHECK_EQ(doc.serialize_html(body_of(doc)),
             "<body><b>bold <i>both</i></b><i> italic</i></body>");
}

TEST_CASE("html: active formatting elements reconstruct across implied block close") {
    // Second <p> implicitly closes first <p> (popping <b> off the open stack while
    // keeping its AFE entry); text "two" reconstructs <b> inside the new <p>.
    Document doc = parse_html("<!doctype html><p><b>one<p>two");
    CHECK_EQ(doc.serialize_html(body_of(doc)),
             "<body><p><b>one</b></p><p><b>two</b></p></body>");
}

TEST_CASE("html: adoption agency moves furthest block out of formatting element") {
    Document doc = parse_html("<!doctype html><b>before<div>inside</b>after</div>");
    CHECK_EQ(doc.serialize_html(body_of(doc)),
             "<body><b>before</b><div><b>inside</b>after</div></body>");
}

TEST_CASE("html: inline formatting wraps closed block when end tag follows block close") {
    Document doc = parse_html("<!doctype html><b>before<div>inside</div></b>after");
    CHECK_EQ(doc.serialize_html(body_of(doc)),
             "<body><b>before<div>inside</div></b>after</body>");
}

TEST_CASE("html: table inserts implicit tbody/tr, closes cells, foster-parents stray text") {
    Document doc = parse_html(
        "<!doctype html><table>stray<tr><td>A<td>B<tr><td>C</table>");
    CHECK_EQ(doc.validate(), "");
    NodeId table = find_tag(doc, "table");
    NodeId tbody = find_tag(doc, "tbody");
    CHECK_EQ(doc.parent(tbody), table);
    CHECK_EQ(doc.child_count(tbody), size_t{2});  // two <tr>s
    const auto tds = all_tags(doc, "td");
    CHECK_EQ(tds.size(), size_t{3});
    CHECK_EQ(doc.text_content(tds[0]), "A");
    CHECK_EQ(doc.text_content(tds[1]), "B");
    CHECK_EQ(doc.text_content(tds[2]), "C");
    // "stray" is foster-parented before <table>, not left inside it.
    CHECK_EQ(doc.text_content(table), "ABC");
    CHECK_EQ(doc.text_content(body_of(doc)), "strayABC");
}

TEST_CASE("html: comments preserved in DOM but excluded from textContent") {
    Document doc = parse_html("<!doctype html><!--top--><p>a<!--mid-->b</p><!---><!-->");
    size_t comments = 0;
    for (NodeId id : doc.descendants(doc.root())) {
        if (doc.node(id).is_comment()) ++comments;
    }
    CHECK_EQ(comments, size_t{4});
    CHECK_EQ(doc.text_content(find_tag(doc, "p")), "ab");
}

TEST_CASE("html: quirks mode detection") {
    TreeBuilder standards("<!DOCTYPE html><p>x");
    standards.parse();
    CHECK(!standards.quirks_mode());

    TreeBuilder no_doctype("<p>x");
    no_doctype.parse();
    CHECK(no_doctype.quirks_mode());
}

TEST_CASE("html: every prefix of a complex document yields a valid DOM") {
    const std::string complex =
        "<!doctype html><html lang=en><head><meta charset=utf-8><title>A &amp; B</title>"
        "<style>.x::before { content: \"</style>\"; }</style></head>"
        "<body class='app'><!-- header --><div id=main><p>Hello <b>world <i>!!</b> end</i>"
        "<ul><li>1<li>2<li>3</ul><table><tr><td>k<td>v</table>"
        "<script>let a = 1 < 2 ? \"<div>\" : '&amp;';</script>"
        "<textarea>\nraw <b> &copy;</textarea><img src='a\"b.png' alt=test>";
    for (size_t len = 0; len <= complex.size(); ++len) {
        TreeBuilder builder(std::string_view(complex).substr(0, len));
        Document doc = builder.parse();
        const std::string err = doc.validate();
        if (!err.empty()) {
            toy::test::fail(__FILE__, __LINE__,
                            "prefix len=" + std::to_string(len) + " invalid: " + err);
        }
    }
    CHECK(true);
}

TEST_CASE("html: nesting depth cap keeps hostile input bounded and valid") {
    std::string hostile;
    for (int i = 0; i < 3000; ++i) hostile += "<div>";
    hostile += "bottom";
    Document doc = parse_html(std::string_view(hostile));
    CHECK_EQ(doc.validate(), "");
    CHECK_EQ(doc.text_content(body_of(doc)), "bottom");
}

TEST_CASE("html: </tr> without </tbody> does not drain open-element stack") {
    toy::html::TreeBuilder b(
        "<body><table><tr><td>c</td></tr></table>\n<style>p{color:red}</style><p id='after'>ok</p></body>");
    toy::dom::Document doc = b.parse();
    CHECK(doc.validate().empty());
    const toy::dom::NodeId body = [&] {
        for (toy::dom::NodeId c : doc.children(doc.root())) {
            if (doc.tag_name(c) == "html") {
                for (toy::dom::NodeId h : doc.children(c)) {
                    if (doc.tag_name(h) == "body") return h;
                }
            }
        }
        return toy::dom::kNullNode;
    }();
    CHECK(body);
    bool found_after_in_body = false;
    for (toy::dom::NodeId id : doc.descendants(body, false)) {
        if (doc.element_id(id) == "after") found_after_in_body = true;
    }
    CHECK(found_after_in_body);
    CHECK_EQ(doc.text_content(body).find("ok") != std::string::npos, true);
}
