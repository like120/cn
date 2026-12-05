// Phase 8 — DOM bindings, event dispatch, incremental pipeline & Tab integration tests.
#include <filesystem>
#include <string>
#include <string_view>

#include "test_framework.hpp"
#include "toy/browser/tab.hpp"
#include "toy/net/static_server.hpp"

namespace {

std::string eval_str(toy::browser::Tab& tab, std::string_view code) {
    auto r = tab.eval(code);
    if (!r.ok) return "EVAL_ERROR: " + r.error;
    const toy::js::Value& v = r.value;
    if (v.is_string()) return v.u.string->utf8;
    if (v.is_undefined()) return "undefined";
    if (v.is_null()) return "null";
    if (v.is_bool()) return v.u.boolean ? "true" : "false";
    if (v.is_number()) return toy::js::number_to_string(v.u.number);
    return "[object " + (v.is_object() ? v.as_object()->class_name : std::string("?")) + "]";
}

std::string eval_err(toy::browser::Tab& tab, std::string_view code) {
    auto r = tab.eval(code);
    if (r.ok) return "<no-throw>";
    if (r.exception.is_object()) {
        toy::js::Completion c;
        toy::js::Value n = tab.vm()->get_prop(r.exception, "name", c);
        if (n.is_string()) return n.u.string->utf8;
    }
    return r.error;
}

}  // namespace

TEST_CASE("dom: node wrappers, traversal, mutation, selectors, innerHTML & dataset") {
    toy::browser::Tab tab;
    CHECK(tab.load_html(R"HTML(<!doctype html>
      <html><head><title>Dom Test</title></head>
      <body>
        <div id="app" class="card main" data-user-id="7" data-x-y-z="deep">
          <p class="msg">Hello <b>world</b></p>
          <ul><li>A</li><li class="sel">B</li></ul>
        </div>
      </body></html>)HTML", "http://example.test/index.html"));
    CHECK(tab.page_errors().empty());

    CHECK_EQ(eval_str(tab, "window === globalThis && window.window === window"), "true");
    CHECK_EQ(eval_str(tab, "document.title"), "Dom Test");
    CHECK_EQ(eval_str(tab, "document.body === document.body"), "true");
    CHECK_EQ(eval_str(tab, "document.getElementById('app') === document.querySelector('#app')"), "true");
    CHECK_EQ(eval_str(tab, "document.querySelector('.msg').textContent"), "Hello world");
    CHECK_EQ(eval_str(tab, "document.querySelector('b').parentNode.tagName"), "P");
    CHECK_EQ(eval_str(tab, "document.querySelectorAll('li').length"), "2");
    CHECK_EQ(eval_str(tab, "document.querySelectorAll('li').map(li => li.textContent).join(',')"), "A,B");
    CHECK_EQ(eval_str(tab, "document.querySelector('.sel').matches('ul > li.sel')"), "true");
    CHECK_EQ(eval_str(tab, "document.querySelector('b').closest('#app').id"), "app");
    CHECK_EQ(eval_str(tab, "document.querySelector('#missing') === null"), "true");
    CHECK_EQ(eval_str(tab, "location.origin + location.pathname"), "http://example.test/index.html");
    CHECK_EQ(eval_err(tab, "document.querySelector('div:::bad(')"), "SyntaxError");

    // dataset DOMStringMap: camelCase <-> data-* + Object.keys enumeration.
    CHECK_EQ(eval_str(tab, "const a = document.getElementById('app'); a.dataset.userId"), "7");
    CHECK_EQ(eval_str(tab, "a.dataset.xYZ"), "deep");
    CHECK_EQ(eval_str(tab, "a.dataset.newCount = 42; a.getAttribute('data-new-count')"), "42");
    CHECK_EQ(eval_str(tab, "Object.keys(a.dataset).sort().join(',')"), "newCount,userId,xYZ");
    CHECK_EQ(eval_err(tab, "a.dataset['bad-key'] = 'x'"), "SyntaxError");

    // Structural DOM creation & insertion.
    CHECK_EQ(eval_str(tab, R"JS(
        const ul = document.querySelector('ul');
        const li = document.createElement('li');
        li.textContent = 'C';
        li.id = 'third';
        ul.appendChild(li);
        const li0 = document.createElement('li');
        li0.textContent = 'Z';
        ul.insertBefore(li0, ul.firstChild);
        const copy = li.cloneNode(true);
        copy.id = 'copy';
        copy.textContent = 'C2';
        ul.append(copy, 'tail');
        ul.children.length + ':' + Array.from(ul.children, e => e.textContent).join('|') +
          ':' + ul.lastChild.nodeType + ':' + ul.lastChild.nodeValue
    )JS"), "5:Z|A|B|C|C2:3:tail");

    // innerHTML fragment parse & serialize; table row context.
    CHECK_EQ(eval_str(tab, R"JS(
        const app = document.getElementById('app');
        app.innerHTML = '<section><span class="k">1</span> &amp; <span>2</span></section>';
        app.firstChild.tagName + ':' + app.querySelectorAll('span').length + ':' +
          app.querySelector('section').textContent
    )JS"), "SECTION:2:1 & 2");
    CHECK_EQ(eval_str(tab, "app.innerHTML"),
             "<section><span class=\"k\">1</span> &amp; <span>2</span></section>");
    CHECK_EQ(eval_str(tab, R"JS(
        const t = document.createElement('table');
        const tr = document.createElement('tr');
        tr.innerHTML = '<td>x</td><td>y</td>';
        tr.children.length + ':' + tr.firstElementChild.tagName
    )JS"), "2:TD");
    CHECK_EQ(eval_str(tab, R"JS(
        const s = app.querySelector('section');
        s.outerHTML = '<article id="replaced">done</article>';
        app.firstElementChild.id + ':' + app.textContent
    )JS"), "replaced:done");
    CHECK_EQ(tab.document()->validate(), "");
}

TEST_CASE("dom: classList (DOMTokenList) & style (CSSStyleDeclaration) / getComputedStyle") {
    toy::browser::Tab tab;
    CHECK(tab.load_html(R"HTML(<!doctype html>
      <style>.box { font-size: 20px; background-color: #00ff00; } .on { color: rgb(1, 2, 3); }</style>
      <div id="b" class="box" style="padding: 4px; color: red !important"></div>)HTML"));
    CHECK_EQ(eval_str(tab, R"JS(
        const b = document.getElementById('b');
        b.classList.add('on', 'wide', 'on');
        b.className + ':' + b.classList.length + ':' + b.classList.item(1) + ':' + b.classList[2]
    )JS"), "box on wide:3:on:wide");
    CHECK_EQ(eval_str(tab, "b.classList.toggle('box') + ':' + b.classList.toggle('box') + ':' + b.className"),
             "false:true:on wide box");
    CHECK_EQ(eval_str(tab, "b.classList.replace('wide', 'narrow') + ':' + b.className"), "true:on narrow box");
    CHECK_EQ(eval_str(tab, "[...b.classList].join('-')"), "on-narrow-box");
    CHECK_EQ(eval_err(tab, "b.classList.add('a b')"), "InvalidCharacterError");
    CHECK_EQ(eval_err(tab, "b.classList.remove('')"), "SyntaxError");

    // Inline CSSOM: initial padding shorthand expanded to 4 longhands + !important color.
    CHECK_EQ(eval_str(tab, "b.style.length"), "5");
    CHECK_EQ(eval_str(tab, "b.style[0] + ',' + b.style[1]"), "padding-top,padding-right");
    CHECK_EQ(eval_str(tab, "b.style.padding"), "4px");
    CHECK_EQ(eval_str(tab, "b.style.getPropertyPriority('color')"), "important");
    // Normal-priority assignment cannot override existing !important inline declaration.
    CHECK_EQ(eval_str(tab, "b.style.color = 'blue'; b.style.color"), "rgb(255, 0, 0)");
    // Invalid values are silently ignored per CSSOM.
    CHECK_EQ(eval_str(tab, "b.style.width = 'banana'; b.style.width"), "");
    CHECK_EQ(eval_str(tab, "b.style.width = '120px'; b.style.width"), "120px");
    // camelCase -> kebab-case & canonical color serialization.
    CHECK_EQ(eval_str(tab, "b.style.backgroundColor = 'red'; b.style.getPropertyValue('background-color')"),
             "rgb(255, 0, 0)");
    CHECK_EQ(eval_str(tab, "b.style.margin = '1px 2px 3px'; [b.style.marginTop, b.style.marginLeft, b.style.margin].join('|')"),
             "1px|2px|1px 2px 3px");
    CHECK_EQ(eval_str(tab, "b.style.setProperty('color', 'rgb(9, 8, 7)', 'important'); b.style.color"),
             "rgb(9, 8, 7)");
    CHECK_EQ(eval_str(tab, "b.style.removeProperty('margin'); b.style.margin + ':' + b.style.marginTop"), ":");
    // Live computed style view: inline background overrides stylesheet; font-size from sheet.
    CHECK_EQ(eval_str(tab, "const cs = getComputedStyle(b); [cs.fontSize, cs.backgroundColor, cs.display, cs.width].join('|')"),
             "20px|rgb(255, 0, 0)|block|120px");
    CHECK_EQ(eval_str(tab, "b.style.removeProperty('background-color'); cs.backgroundColor"),
             "rgb(0, 255, 0)");
    CHECK_EQ(eval_str(tab, "b.hidden = true; cs.display"), "none");
}

TEST_CASE("events: capture/target/bubble, stop[Immediate]Propagation, once, snapshot & microtasks") {
    toy::browser::Tab tab;
    CHECK(tab.load_html(R"HTML(<!doctype html>
      <body onload="window.__loaded = (window.__loaded || 0) + 1">
        <div id="outer"><div id="inner"><button id="btn" onclick="log.push('inline:' + this.id + ':' + getElementById('outer').id + ':' + event.type)">Go</button></div></div>
      </body>)HTML"));

    CHECK_EQ(eval_str(tab, "window.__loaded"), "1");
    CHECK_EQ(eval_str(tab, R"JS(
        window.log = [];
        const outer = document.getElementById('outer');
        const inner = document.getElementById('inner');
        const btn = document.getElementById('btn');
        const rec = name => function(e) { log.push(name + ':' + e.eventPhase + ':' + e.currentTarget.id || name); };
        window.addEventListener('click', e => log.push('win:c:' + e.eventPhase), true);
        window.addEventListener('click', e => log.push('win:b:' + e.eventPhase), false);
        outer.addEventListener('click', e => log.push('outer:c:' + e.eventPhase), true);
        outer.addEventListener('click', e => log.push('outer:b:' + e.eventPhase), false);
        inner.addEventListener('click', e => log.push('inner:b:' + e.eventPhase), false);
        btn.addEventListener('click', e => log.push('btn:c:' + e.eventPhase), true);
        btn.addEventListener('click', e => {
            log.push('btn:1:' + e.eventPhase + ':' + e.target.id);
            Promise.resolve().then(() => log.push('micro-after-btn1'));
        });
        btn.addEventListener('click', () => log.push('btn:2'));
        btn.click();
        log.join('|')
    )JS"),
             "win:c:1|outer:c:1|btn:c:2|btn:1:2:btn|micro-after-btn1|btn:2|inline:btn:outer:click|"
             "inner:b:3|outer:b:3|win:b:3");

    // stopPropagation at capture ancestor blocks target & bubble.
    CHECK_EQ(eval_str(tab, R"JS(
        log = [];
        const stopCap = e => e.stopPropagation();
        outer.addEventListener('click', stopCap, true);
        btn.click();
        outer.removeEventListener('click', stopCap, true);
        log.join('|')
    )JS"), "win:c:1|outer:c:1");

    // stopPropagation at target stops ancestors' bubble but NOT other target listeners;
    // stopImmediatePropagation stops remaining target listeners too.
    CHECK_EQ(eval_str(tab, R"JS(
        const t = document.createElement('div');
        document.body.appendChild(t);
        log = [];
        t.addEventListener('x', e => { log.push('a'); e.stopPropagation(); });
        t.addEventListener('x', () => log.push('b'));
        document.body.addEventListener('x', () => log.push('body'));
        t.dispatchEvent(new Event('x', {bubbles: true}));
        const s = t.dispatchEvent(new Event('x'));
        log.push('default:' + s);
        log.join('|')
    )JS"), "a|b|a|b|default:true");

    CHECK_EQ(eval_str(tab, R"JS(
        log = [];
        t.addEventListener('y', e => { log.push('1'); e.stopImmediatePropagation(); });
        t.addEventListener('y', () => log.push('2'));
        t.dispatchEvent(new Event('y'));
        log.join('|')
    )JS"), "1");

    // once + removal-during-dispatch + add-during-dispatch snapshot.
    CHECK_EQ(eval_str(tab, R"JS(
        log = [];
        const late = () => log.push('late');
        const second = () => log.push('second');
        t.addEventListener('z', () => {
            log.push('first');
            t.removeEventListener('z', second);
            t.addEventListener('z', late);
        });
        t.addEventListener('z', second);
        t.addEventListener('z', () => log.push('once'), {once: true});
        t.dispatchEvent(new Event('z'));
        t.dispatchEvent(new Event('z'));
        log.join('|')
    )JS"), "first|once|first|late");

    // preventDefault: cancelable vs passive; inline handler returning false.
    CHECK_EQ(eval_str(tab, R"JS(
        const a = document.createElement('a');
        a.setAttribute('href', 'http://example.test/should-not-navigate');
        a.setAttribute('onclick', 'return false');
        document.body.appendChild(a);
        let ok = a.dispatchEvent(new MouseEvent('click', {bubbles: true, cancelable: true}));
        const p = document.createElement('div');
        p.addEventListener('q', e => e.preventDefault(), {passive: true});
        let passiveOk = p.dispatchEvent(new Event('q', {cancelable: true}));
        ok + ':' + passiveOk
    )JS"), "false:true");

    // handleEvent object listener + IDL onclick property.
    CHECK_EQ(eval_str(tab, R"JS(
        log = [];
        const h = { n: 5, handleEvent(e) { log.push('obj:' + this.n + ':' + e.type); } };
        t.addEventListener('h', h);
        t.dispatchEvent(new Event('h'));
        t.onclick = function(e) { log.push('idl:' + (this === t)); };
        t.click();
        t.onclick = null;
        t.click();
        log.join('|')
    )JS"), "obj:5:h|win:c:1|idl:true|win:b:3|win:c:1|win:b:3");
}

TEST_CASE("tab: geometry, incremental dirty pipeline (paint < style < layout) & scroll") {
    toy::browser::Tab tab;
    CHECK(tab.load_html(R"HTML(<!doctype html>
      <style>
        body { margin: 0; }
        #swatch { width: 100px; height: 60px; background-color: #ff0000; }
        #swatch.hover { background-color: #0000ff; }
        #tall { height: 900px; }
      </style>
      <div id="swatch"></div>
      <div id="tall">spacer</div>)HTML"));

    auto bmp0 = tab.render();
    auto c0 = bmp0.sample_straight(10, 10);
    CHECK_EQ(int(c0.r), 255);
    CHECK_EQ(int(c0.b), 0);

    const auto s0 = tab.stats();
    CHECK(s0.layout_builds >= 1);

    // Color-only class change: rebuilds style + display list, SKIPS layout via exact diff.
    CHECK_EQ(eval_str(tab, "document.getElementById('swatch').classList.add('hover'); 'ok'"), "ok");
    auto bmp1 = tab.render();
    auto c1 = bmp1.sample_straight(10, 10);
    CHECK_EQ(int(c1.r), 0);
    CHECK_EQ(int(c1.b), 255);
    const auto s1 = tab.stats();
    CHECK_EQ(s1.layout_builds, s0.layout_builds);
    CHECK(s1.skipped_layouts > s0.skipped_layouts);
    CHECK(s1.style_builds > s0.style_builds);
    CHECK(s1.display_list_builds > s0.display_list_builds);

    // Geometry change (width): MUST trigger full relayout.
    CHECK_EQ(eval_str(tab, "document.getElementById('swatch').style.width = '140px'; 'ok'"), "ok");
    auto bmp2 = tab.render();
    const auto s2 = tab.stats();
    CHECK_EQ(s2.layout_builds, s1.layout_builds + 1);
    auto c2 = bmp2.sample_straight(120, 10);
    CHECK_EQ(int(c2.b), 255);

    // getBoundingClientRect before & after scroll; scroll reuses style/layout/display list.
    CHECK_EQ(eval_str(tab, "const r = document.getElementById('swatch').getBoundingClientRect(); [r.x, r.y, r.width, r.height].join(',')"),
             "0,0,140,60");
    CHECK(tab.scroll_to(30.0));
    CHECK_EQ(eval_str(tab, "document.getElementById('swatch').getBoundingClientRect().y"), "-30");
    auto bmp3 = tab.render();
    const auto s3 = tab.stats();
    CHECK_EQ(s3.layout_builds, s2.layout_builds);
    CHECK_EQ(s3.style_builds, s2.style_builds);
    CHECK_EQ(s3.display_list_builds, s2.display_list_builds);
    CHECK_EQ(s3.rasterizations, s2.rasterizations + 1);
    auto at0 = bmp3.sample_straight(10, 0);  // was y=30 (blue swatch)
    CHECK_EQ(int(at0.b), 255);
    auto at50 = bmp3.sample_straight(10, 50);  // was y=80 (white body)
    CHECK_EQ(int(at50.r), 255);
    CHECK_EQ(int(at50.b), 255);
    (void)bmp2;
}

TEST_CASE("tab: hit-test click, focus, checkbox/radio rollback & form submit") {
    toy::browser::Tab tab;
    CHECK(tab.load_html(R"HTML(<!doctype html>
      <style>
        body { margin: 0; }
        button { width: 120px; height: 40px; }
      </style>
      <button id="inc">+1</button>
      <form id="f">
        <input id="cb" type="checkbox">
        <input id="r1" type="radio" name="g" checked>
        <input id="r2" type="radio" name="g">
        <button id="send" type="submit">Send</button>
      </form>
      <script>
        window.count = 0;
        window.trace = [];
        const inc = document.getElementById('inc');
        inc.addEventListener('click', e => { count++; trace.push('focus=' + (document.activeElement === inc)); });
        const cb = document.getElementById('cb');
        cb.addEventListener('change', () => trace.push('cb-change:' + cb.checked));
        document.getElementById('f').addEventListener('submit', e => {
            e.preventDefault();
            trace.push('submit');
        });
      </script>)HTML"));

    // Real hit-test at (20, 20) inside the 120x40 button.
    CHECK(tab.click(20.0, 20.0));
    CHECK_EQ(eval_str(tab, "count"), "1");
    CHECK_EQ(eval_str(tab, "trace.join('|')"), "focus=true");

    // Checkbox activation -> input + change.
    CHECK(tab.click_selector("#cb"));
    CHECK_EQ(eval_str(tab, "cb.checked"), "true");
    CHECK_EQ(eval_str(tab, "trace[trace.length - 1]"), "cb-change:true");

    // preventDefault on click rolls back checkbox state and suppresses change.
    CHECK_EQ(eval_str(tab, "cb.addEventListener('click', e => e.preventDefault(), {once: true}); 'ok'"), "ok");
    CHECK(tab.click_selector("#cb"));
    CHECK_EQ(eval_str(tab, "cb.checked"), "true");
    CHECK_EQ(eval_str(tab, "trace[trace.length - 1]"), "cb-change:true");

    // Radio group mutual exclusion.
    CHECK(tab.click_selector("#r2"));
    CHECK_EQ(eval_str(tab, "document.getElementById('r1').checked + ':' + document.getElementById('r2').checked"), "false:true");

    // Submit button click -> form submit (prevented from navigating).
    CHECK(tab.click_selector("#send"));
    CHECK_EQ(eval_str(tab, "trace[trace.length - 1]"), "submit");

    // preventDefault on button click blocks form submission.
    CHECK_EQ(eval_str(tab, "document.getElementById('send').addEventListener('click', e => e.preventDefault(), {once: true}); 'ok'"), "ok");
    CHECK(tab.click_selector("#send"));
    CHECK_EQ(eval_str(tab, "trace[trace.length - 1]"), "submit");
}

TEST_CASE("tab: document lifecycle ordering, virtual timers & async DOM updates") {
    toy::browser::Tab tab;
    CHECK(tab.load_html(R"HTML(<!doctype html>
      <body>
        <div id="out">init</div>
        <script>
          window.order = ['script:' + document.readyState];
          Promise.resolve().then(() => order.push('micro'));
          document.addEventListener('DOMContentLoaded', () => order.push('dcl:' + document.readyState));
          window.addEventListener('load', () => order.push('load:' + document.readyState));
          setTimeout(() => {
            order.push('t0:' + Math.round(performance.now()));
            document.getElementById('out').textContent = 't0-done';
          }, 0);
          let ticks = 0;
          const iv = setInterval(() => {
            ticks++;
            order.push('iv:' + Math.round(performance.now()));
            if (ticks === 3) clearInterval(iv);
          }, 20);
          (async () => {
            await new Promise(r => setTimeout(r, 35));
            order.push('async:' + Math.round(performance.now()));
            document.getElementById('out').textContent += '+async';
          })();
          order.push('sync-end');
        </script>
      </body>)HTML"));

    CHECK_EQ(eval_str(tab, "order.join('|')"),
             "script:loading|sync-end|micro|dcl:interactive|load:complete");
    CHECK_EQ(eval_str(tab, "document.getElementById('out').textContent"), "init");

    tab.advance_time(0.0);
    CHECK_EQ(eval_str(tab, "order.slice(5).join('|')"), "t0:0");
    CHECK_EQ(eval_str(tab, "document.getElementById('out').textContent"), "t0-done");

    tab.advance_time(19.0);
    CHECK_EQ(eval_str(tab, "order.slice(6).join('|')"), "");
    tab.advance_time(21.0);  // t=40: iv@20, async@35, iv@40
    CHECK_EQ(eval_str(tab, "order.slice(6).join('|')"), "iv:20|async:35|iv:40");
    CHECK_EQ(eval_str(tab, "document.getElementById('out').textContent"), "t0-done+async");
    tab.advance_time(100.0);
    CHECK_EQ(eval_str(tab, "order.slice(9).join('|')"), "iv:60");
    CHECK(tab.page_errors().empty());
}

TEST_CASE("tab: HTTP navigation, external scripts/styles, <a href> & back/forward JS state") {
    toy::net::StaticSiteServer srv;
    srv.add_page("/app.js", "text/javascript", R"JS(
        window.visits = (window.visits || 0) + 1;
        window.counter = 0;
        document.getElementById('btn').addEventListener('click', () => {
            counter++;
            document.getElementById('val').textContent = String(counter);
        });
        document.getElementById('stay').addEventListener('click', e => e.preventDefault());
        document.getElementById('jump').addEventListener('click', () => {
            // Re-entrant script navigation while Page bindings are on stack: must be deferred safely.
            location.href = '/two.html';
        });
    )JS");
    srv.add_page("/index.html", "text/html", R"HTML(<!doctype html>
      <html><head><title>One</title>
        <link rel="stylesheet" href="/style.css">
        <script src="/app.js"></script>
      </head><body>
        <button id="btn">inc</button> <span id="val">0</span>
        <div><a id="go" href="/two.html">go two</a></div>
        <div><a id="stay" href="/two.html">stay</a></div>
        <div><button id="jump">script jump</button></div>
      </body></html>)HTML");
    srv.add_page("/two.html", "text/html", R"HTML(<!doctype html>
      <html><head><title>Two</title></head>
      <body><h1>Page Two</h1><script>window.twoMark = 'alive';</script></body></html>)HTML");
    srv.add_page("/style.css", "text/css", "#val { color: #123456; font-size: 18px; }");
    CHECK(srv.start());

    toy::browser::Tab tab;
    CHECK(tab.navigate(srv.url("/index.html")));
    CHECK_EQ(tab.title(), "One");
    CHECK_EQ(eval_str(tab, "visits"), "1");
    CHECK_EQ(eval_str(tab, "getComputedStyle(document.getElementById('val')).color"), "rgb(18, 52, 86)");

    // Increment twice via hit-test clicks.
    CHECK(tab.click_selector("#btn"));
    CHECK(tab.click_selector("#btn"));
    CHECK_EQ(eval_str(tab, "counter"), "2");
    CHECK_EQ(eval_str(tab, "document.getElementById('val').textContent"), "2");

    // preventDefault link stays on page One.
    CHECK(tab.click_selector("#stay"));
    CHECK_EQ(tab.title(), "One");

    // Real <a href> activation navigates to page Two.
    CHECK(tab.click_selector("#go"));
    CHECK_EQ(tab.title(), "Two");
    CHECK_EQ(tab.url(), srv.url("/two.html"));
    CHECK_EQ(eval_str(tab, "twoMark"), "alive");
    CHECK_EQ(eval_str(tab, "typeof counter"), "undefined");  // fresh JS realm on navigation

    // back() restores page One WITH its live JS state & DOM text intact (no reload).
    CHECK(tab.can_go_back());
    CHECK(tab.back());
    CHECK_EQ(tab.title(), "One");
    CHECK_EQ(eval_str(tab, "visits"), "1");
    CHECK_EQ(eval_str(tab, "counter"), "2");
    CHECK_EQ(eval_str(tab, "document.getElementById('val').textContent"), "2");

    // forward() restores page Two's realm.
    CHECK(tab.can_go_forward());
    CHECK(tab.forward());
    CHECK_EQ(tab.title(), "Two");
    CHECK_EQ(eval_str(tab, "twoMark"), "alive");

    // Back again, then re-entrant location.href inside click handler.
    CHECK(tab.back());
    CHECK(tab.click_selector("#jump"));
    CHECK_EQ(tab.title(), "Two");
    CHECK(tab.page_errors().empty());
    srv.stop();
}

TEST_CASE("tab: fragment scroll, hashchange, pushState/popstate & PNG export") {
    toy::browser::Tab tab;
    CHECK(tab.load_html(R"HTML(<!doctype html>
      <html><head><title>Frag</title></head>
      <body style="margin:0">
        <a id="down" href="#target">down</a>
        <div style="height:800px"></div>
        <div id="target" style="width:50px;height:50px;background:#00ff00">T</div>
        <script>
          window.hashes = [];
          window.pops = 0;
          window.addEventListener('hashchange', e => hashes.push(e.newURL.split('#')[1]));
          window.addEventListener('popstate', e => pops++);
        </script>
      </body></html>)HTML", "http://example.test/app/"));

    CHECK(tab.click_selector("#down"));
    CHECK(tab.scroll_y() > 100.0);
    CHECK_EQ(eval_str(tab, "location.hash"), "#target");
    CHECK_EQ(eval_str(tab, "hashes.join(',')"), "target");
    CHECK_EQ(eval_str(tab, "Math.round(document.getElementById('target').getBoundingClientRect().y) < 600"), "true");

    CHECK_EQ(eval_str(tab, "history.pushState({step: 1}, '', '/app/wizard/2'); location.pathname"), "/app/wizard/2");
    CHECK_EQ(eval_str(tab, "history.state.step"), "1");

    std::string err = tab.save_png("out/test-phase8-tab.png", false);
    CHECK_EQ(err, "");
    CHECK(std::filesystem::exists("out/test-phase8-tab.png"));
    std::filesystem::remove("out/test-phase8-tab.png");
    CHECK(tab.page_errors().empty());
}
