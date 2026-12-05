#include "toy/net/document_loader.hpp"

#include <algorithm>
#include <unordered_map>
#include <utility>

#include "toy/html/parser.hpp"
#include "toy/util/string.hpp"

namespace toy::net {

namespace {

bool rel_is_stylesheet(std::string_view rel) {
    bool found = false;
    for (std::string_view tok : util::split_ascii_whitespace(rel)) {
        if (util::ascii_iequals(tok, "alternate")) return false;
        if (util::ascii_iequals(tok, "stylesheet")) found = true;
    }
    return found;
}

bool contains_import_ci(std::string_view s) {
    if (s.size() < 7) return false;
    for (size_t i = 0; i + 7 <= s.size(); ++i) {
        if (s[i] == '@' && util::ascii_iequals(s.substr(i + 1, 6), "import")) return true;
    }
    return false;
}

void append_tls_log(const FetchResult& res, std::vector<std::string>& log, std::string_view tag) {
    for (const auto& t : res.tls_handshakes) {
        log.push_back(std::string(tag) + ": tls " + t.summary());
    }
}

}  // namespace

void DocumentLoader::expand_imports(std::vector<css::RuleWrapper>& rules, const Url& sheet_url,
                                    std::vector<std::string>& chain, std::vector<std::string>& log,
                                    int depth) {
    std::vector<css::RuleWrapper> out;
    out.reserve(rules.size());
    bool seen_non_import = false;

    for (auto& wrapper : rules) {
        auto* imp = std::get_if<css::ImportRule>(&wrapper.data);
        if (!imp) {
            seen_non_import = true;
            out.push_back(std::move(wrapper));
            continue;
        }
        if (seen_non_import) {
            log.push_back("css: ignored @import \"" + imp->url +
                          "\" appearing after non-@import rules in " + sheet_url.without_fragment());
            continue;
        }
        if (!sheet_url.valid()) {
            log.push_back("css: cannot resolve relative @import \"" + imp->url + "\" without base URL");
            continue;
        }
        auto target = resolve_url(sheet_url, imp->url);
        if (!target) {
            log.push_back("css: invalid @import URL \"" + imp->url + "\" in " + sheet_url.without_fragment());
            continue;
        }
        const std::string key = target->without_fragment();
        if (std::find(chain.begin(), chain.end(), key) != chain.end()) {
            log.push_back("css: @import cycle skipped: " + key);
            continue;
        }
        if (depth >= opts_.max_import_depth) {
            log.push_back("css: @import depth limit reached at " + key);
            continue;
        }
        if (sheets_loaded_ >= opts_.max_stylesheets) {
            log.push_back("css: stylesheet budget exhausted at " + key);
            continue;
        }
        ++sheets_loaded_;
        FetchResult res = loader_.fetch(*target);
        append_tls_log(res, log, "css");
        if (!res.ok) {
            log.push_back("css: failed to load " + key + " (" +
                          (res.error.empty() ? "HTTP " + std::to_string(res.status) : res.error) + ")");
            continue;
        }
        log.push_back("css: loaded @import " + res.final_url.without_fragment());
        chain.push_back(key);
        auto sub = css::parse_css(std::string(res.body_text()), res.final_url.without_fragment());
        expand_imports(sub.rules, res.final_url, chain, log, depth + 1);
        chain.pop_back();

        if (imp->media) {
            if (imp->media->media_type != "__invalid__") {
                css::MediaRule mr;
                mr.order = imp->order;
                mr.query = *imp->media;
                mr.rules = std::move(sub.rules);
                out.emplace_back(std::move(mr));
            } else {
                log.push_back("css: @import with invalid media query ignored: " + key);
            }
        } else {
            for (auto& r : sub.rules) out.push_back(std::move(r));
        }
    }
    rules = std::move(out);
}

css::Stylesheet DocumentLoader::load_stylesheet(std::string_view css_text, const Url& sheet_url,
                                                std::vector<std::string>& log) {
    auto sheet = css::parse_css(std::string(css_text), sheet_url.valid() ? sheet_url.without_fragment()
                                                                        : std::string("<inline>"));
    std::vector<std::string> chain;
    if (sheet_url.valid()) chain.push_back(sheet_url.without_fragment());
    expand_imports(sheet.rules, sheet_url, chain, log, 0);
    return sheet;
}

LoadedPage DocumentLoader::load(std::string_view url_str) {
    LoadedPage page;
    auto u = parse_url(url_str);
    if (!u) {
        page.error = "invalid or unsupported URL: " + std::string(url_str);
        return page;
    }
    return load(*u);
}

LoadedPage DocumentLoader::load(const Url& url) {
    LoadedPage page;
    sheets_loaded_ = 0;

    FetchResult res = loader_.fetch(url);
    page.http_status = res.status;
    page.url = res.final_url.valid() ? res.final_url : url;
    page.url.has_fragment = false;
    page.url.fragment.clear();
    page.base_url = page.url;
    page.log = [&] {
        std::vector<std::string> entries;
        entries.push_back("doc: GET " + url.without_fragment() + " -> " +
                          (res.status ? std::to_string(res.status) : "ERR") + " (" +
                          std::to_string(res.body.size()) + " bytes)");
        for (const auto& r : res.redirect_chain) {
            entries.push_back("doc: redirect -> " + r.without_fragment());
        }
        append_tls_log(res, entries, "doc");
        return entries;
    }();

    // HTML Standard §4.6.2 / §8: non-2xx HTTP responses with an HTML body still render
    // (browser error pages); transport failures produce no document.
    if (!res.transport_ok) {
        page.error = res.error.empty() ? "failed to fetch document" : res.error;
        return page;
    }
    if (!res.ok) {
        page.log.push_back("doc: non-2xx status " + std::to_string(res.status) +
                           " — rendering response body as browser error page");
    }

    populate_from_html(res.body_text(), page.url, page);
    return page;
}

void DocumentLoader::populate_from_html(std::string_view html_bytes, const Url& doc_url,
                                        LoadedPage& page) {
    page.url = doc_url;
    page.url.has_fragment = false;
    page.url.fragment.clear();
    page.base_url = page.url;
    if (html_bytes.size() >= 3 && static_cast<uint8_t>(html_bytes[0]) == 0xEF &&
        static_cast<uint8_t>(html_bytes[1]) == 0xBB && static_cast<uint8_t>(html_bytes[2]) == 0xBF) {
        html_bytes.remove_prefix(3);  // UTF-8 BOM
    }
    page.document = html::TreeBuilder(html_bytes).parse();
    page.ok = true;

    // First <base href> in tree order sets the document base URL (HTML §4.2.3).
    if (opts_.load_stylesheets) {
        for (dom::NodeId id : page.document.descendants(page.document.root(), true)) {
            if (page.document.tag_name(id) == "base") {
                if (const auto href = page.document.get_attribute(id, "href")) {
                    if (auto b = resolve_url(page.url, *href)) {
                        page.base_url = *b;
                        page.log.push_back("doc: <base href> -> " + page.base_url.without_fragment());
                    } else {
                        page.log.push_back("doc: ignored invalid <base href=\"" + std::string(*href) + "\">");
                    }
                    break;
                }
            }
        }

        // Fetch each distinct stylesheet URL at most once per document (real sites such as
        // GitHub repeat identical <link> tags across turbo frames), while still appending an
        // ExternalSheet at every DOM position so cascade order stays identical.
        std::unordered_map<std::string, FetchResult> link_fetch_cache;
        for (dom::NodeId id : page.document.descendants(page.document.root(), true)) {
            const std::string_view tag = page.document.tag_name(id);
            if (tag == "link") {
                if (page.document.has_attribute(id, "disabled")) continue;
                const auto rel = page.document.get_attribute(id, "rel");
                const auto href = page.document.get_attribute(id, "href");
                if (!rel || !href || !rel_is_stylesheet(*rel)) continue;
                auto target = resolve_url(page.base_url, *href);
                if (!target) {
                    page.log.push_back("css: invalid <link href=\"" + std::string(*href) + "\">");
                    continue;
                }
                if (sheets_loaded_ >= opts_.max_stylesheets) {
                    page.log.push_back("css: stylesheet budget exhausted at <link>");
                    break;
                }
                const std::string cache_key = target->without_fragment();
                auto [cache_it, inserted] = link_fetch_cache.try_emplace(cache_key);
                if (inserted) {
                    ++sheets_loaded_;
                    cache_it->second = loader_.fetch(*target);
                    append_tls_log(cache_it->second, page.log, "css");
                }
                const FetchResult& css_res = cache_it->second;
                if (!css_res.ok) {
                    page.log.push_back("css: <link> failed " + target->without_fragment() + " (" +
                                       css_res.error + ")");
                    continue;
                }
                page.log.push_back("css: <link> loaded " + css_res.final_url.without_fragment());
                auto sheet = load_stylesheet(css_res.body_text(), css_res.final_url, page.log);
                page.external_sheets.push_back(style::ExternalSheet{id, std::move(sheet)});
            } else if (tag == "style") {
                if (page.document.has_attribute(id, "disabled")) continue;
                const std::string text = page.document.text_content(id);
                if (!contains_import_ci(text)) continue;  // let build_style_tree parse fast path
                ++sheets_loaded_;
                auto sheet = load_stylesheet(text, page.base_url, page.log);
                page.inline_style_sheets.emplace(id.index, std::move(sheet));
                page.log.push_back("css: <style> @import rules expanded");
            }
        }
    }
}

LoadedPage load_page(const Url& url, const LoadOptions& net_opts, const PageLoadOptions& page_opts) {
    return DocumentLoader(ResourceLoader(net_opts), page_opts).load(url);
}

}  // namespace toy::net
