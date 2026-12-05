// Phase 7 — Document & stylesheet dependency loader.
//
// Loads an HTML document via ResourceLoader, resolves <base href>, discovers
// <link rel="stylesheet"> and <style> blocks in tree order, and recursively
// expands CSS `@import` rules IN PLACE (CSS 2.2 §6.3 / CSS Cascade 4):
//   * @import URLs resolve against the URL of the CONTAINING stylesheet.
//   * Imported rules precede the importing rule's own declarations in cascade order.
//   * @import appearing after any style/@media rule is ignored per CSS 2.2 §6.3.
//   * Ancestor-chain cycle detection drops cyclic imports without dropping
//     legitimate diamond imports (A imports B and C; both import shared D).
//   * Depth & total-sheet budgets bound adversarial import graphs.
#pragma once

#include <cstdint>
#include <string>
#include <string_view>
#include <unordered_map>
#include <vector>

#include "toy/css/parser.hpp"
#include "toy/dom/document.hpp"
#include "toy/net/loader.hpp"
#include "toy/style/style_tree.hpp"

namespace toy::net {

struct PageLoadOptions {
    size_t max_stylesheets = 256;
    int max_import_depth = 16;
    bool load_stylesheets = true;
};

struct LoadedPage {
    bool ok = false;
    Url url;       // final URL after redirects (sans fragment)
    Url base_url;  // after first <base href="..."> in tree order
    dom::Document document;
    std::vector<style::ExternalSheet> external_sheets;
    std::unordered_map<uint32_t, css::Stylesheet> inline_style_sheets;  // <style> with @import
    std::vector<std::string> log;
    std::string error;
    int http_status = 0;

    style::StyleTree build_styles(const style::StyleContext& ctx = {}) const {
        return style::build_style_tree(document, external_sheets, ctx, &inline_style_sheets);
    }
};

class DocumentLoader {
public:
    explicit DocumentLoader(ResourceLoader loader, PageLoadOptions opts = {})
        : loader_(std::move(loader)), opts_(opts) {}

    const ResourceLoader& resources() const { return loader_; }

    LoadedPage load(const Url& url);
    LoadedPage load(std::string_view url_str);

    // Populates `page` (document, base_url, external_sheets, inline_style_sheets) from
    // in-memory HTML bytes at `doc_url` (used by Tab::load_html & data: documents).
    void populate_from_html(std::string_view html_bytes, const Url& doc_url, LoadedPage& page);

    // Parses CSS and expands all leading @import rules in place. `sheet_url` is the
    // base URL for relative @import resolution (may be invalid for synthetic sheets).
    css::Stylesheet load_stylesheet(std::string_view css_text, const Url& sheet_url,
                                    std::vector<std::string>& log);

private:
    void expand_imports(std::vector<css::RuleWrapper>& rules, const Url& sheet_url,
                        std::vector<std::string>& chain, std::vector<std::string>& log, int depth);

    ResourceLoader loader_;
    PageLoadOptions opts_;
    size_t sheets_loaded_ = 0;
};

// Convenience: URL -> LoadedPage (DOM + resolved stylesheets + load log).
LoadedPage load_page(const Url& url, const LoadOptions& net_opts = {},
                     const PageLoadOptions& page_opts = {});

}  // namespace toy::net
