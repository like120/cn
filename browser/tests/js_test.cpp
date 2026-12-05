#include <cmath>
#include <string>

#include "test_framework.hpp"
#include "toy/js/parser.hpp"
#include "toy/js/vm.hpp"

namespace {

toy::js::Value run_ok(toy::js::Vm& vm, std::string_view src) {
    auto r = vm.execute(src, "<test>");
    if (!r.ok) {
        std::fprintf(stderr, "JS failed: %s\nSource: %.*s\n", r.error.c_str(),
                     static_cast<int>(src.size()), src.data());
    }
    CHECK(r.ok);
    return r.value;
}

double num(toy::js::Vm& vm, std::string_view expr) {
    toy::js::Completion c;
    return vm.to_number(run_ok(vm, expr), c);
}

std::string str(toy::js::Vm& vm, std::string_view expr) {
    toy::js::Completion c;
    return vm.to_utf8(run_ok(vm, expr), c);
}

bool boolean(toy::js::Vm& vm, std::string_view expr) {
    return vm.to_boolean(run_ok(vm, expr));
}

}  // namespace

TEST_CASE("js: number_to_string ECMAScript cutoffs & round-trip") {
    using toy::js::number_to_string;
    CHECK_EQ(number_to_string(0.0), "0");
    CHECK_EQ(number_to_string(-0.0), "0");
    CHECK_EQ(number_to_string(0.1 + 0.2), "0.30000000000000004");
    CHECK_EQ(number_to_string(1e-6), "0.000001");
    CHECK_EQ(number_to_string(1e-7), "1e-7");
    CHECK_EQ(number_to_string(1e20), "100000000000000000000");
    CHECK_EQ(number_to_string(1e21), "1e+21");
    CHECK_EQ(number_to_string(-123.456), "-123.456");
    CHECK_EQ(number_to_string(9007199254740991.0), "9007199254740991");
    for (double d : {0.1, 1.0 / 3.0, 2.2250738585072014e-308, 1.7976931348623157e308, 123456789.125}) {
        CHECK_EQ(std::strtod(number_to_string(d).c_str(), nullptr), d);
    }
}

TEST_CASE("js: expressions, coercion, precedence, ASI & regex/division context") {
    toy::js::Vm vm;
    CHECK_EQ(num(vm, "1 + 2 * 3 ** 2"), 19.0);
    CHECK_EQ(num(vm, "2 ** 3 ** 2"), 512.0);  // right-associative
    CHECK_EQ(str(vm, "'5' + 3"), "53");
    CHECK_EQ(num(vm, "'5' - 3"), 2.0);
    CHECK_EQ(str(vm, "[] + []"), "");
    CHECK_EQ(num(vm, "[5] + 0"), 50.0);  // [5] -> "5", "5"+0 -> "50" -> 50
    CHECK(boolean(vm, "null == undefined"));
    CHECK(!boolean(vm, "null === undefined"));
    CHECK(boolean(vm, "'0' == false"));
    CHECK(!boolean(vm, "'0' === false"));
    CHECK(!boolean(vm, "NaN === NaN"));
    CHECK(boolean(vm, "Object.is(NaN, NaN) && !Object.is(0, -0)"));
    CHECK(boolean(vm, "'😀' < '\\uFFFF'"));  // UTF-16 code-unit order: 0xD83D < 0xFFFF
    CHECK_EQ(num(vm, "-1 >>> 0"), 4294967295.0);
    CHECK_EQ(num(vm, "-8 >> 2"), -2.0);
    CHECK_EQ(num(vm, "-8 >>> 2"), 1073741822.0);
    CHECK_EQ(num(vm, "let a; a ?" "?= 7; a ||= 9; let b = 0; b &&= 5; a + b"), 7.0);
    CHECK_EQ(num(vm, "null?.x?.y ?? 42"), 42.0);
    CHECK_EQ(num(vm, "({a: null}).a?.b.c ?? 9"), 9.0);  // whole chain short-circuits
    auto grouped = vm.execute("let x = null; try { (x?.a).b; } catch (e) { 'caught'; }");
    CHECK(grouped.ok);
    CHECK_EQ(str(vm, "let x = null; try { (x?.a).b; } catch (e) { 'caught'; }"), "caught");

    // ASI: return newline returns undefined; postfix ++ cannot cross newline.
    CHECK(boolean(vm, "(function() { return\n 42; })() === undefined"));
    CHECK_EQ(num(vm, "let x = 1; let y = 2; x\n++y; x * 10 + y"), 13.0);
    // Regex after control-statement ')' vs division after expression.
    CHECK_EQ(num(vm, "let x = 12 / 2 / 3; if (x === 2) /a+/.test('caa'); x"), 2.0);
    CHECK(boolean(vm, "if (true) /a+/i.test('BAA');"));
    CHECK_EQ(str(vm, "`hi ${1 + 2} ${`in${'x'}er`}!`"), "hi 3 inxer!");
}

TEST_CASE("js: closures, TDZ, var hoisting, prototypes, this & destructuring") {
    toy::js::Vm vm;
    CHECK_EQ(str(vm, "typeof hoisted"), "undefined");
    CHECK_EQ(str(vm, "try { let x = y; let y = 1; } catch (e) { e.constructor.name; }"),
             "ReferenceError");
    run_ok(vm, "var hoisted = 5;");
    CHECK_EQ(num(vm, "globalThis.hoisted"), 5.0);
    run_ok(vm, "globalThis.dynamicGlobal = 11;");
    CHECK_EQ(num(vm, "dynamicGlobal"), 11.0);

    CHECK_EQ(num(vm, R"JS(
        function counter() { let n = 0; return () => ++n; }
        const c1 = counter(), c2 = counter();
        c1(); c1(); c2(); c1();
    )JS"), 3.0);

    CHECK_EQ(str(vm, "try { const k = 1; k = 2; } catch (e) { e.name; }"), "TypeError");
    CHECK_EQ(num(vm, R"JS(
        function sum({a = 1, b: [x, ...rest] = [2, 3, 4]} = {}, ...tail) {
            return a + x + rest.reduce((s, v) => s + v, 0) + tail.length;
        }
        sum({b: [10, 20, 30]}, 9, 9);
    )JS"), 63.0);
    CHECK_EQ(num(vm, "let {p = 7, ...others} = {q: 1, r: 2}; p + Object.keys(others).length;"), 9.0);
    CHECK_EQ(num(vm, "let [u = 3, , v = 5] = [undefined, 99]; u + v;"), 8.0);

    CHECK_EQ(num(vm, R"JS(
        function Point(x, y) { this.x = x; this.y = y; }
        Point.prototype.norm2 = function() { return this.x * this.x + this.y * this.y; };
        const p = new Point(3, 4);
        if (!(p instanceof Point) || !(p instanceof Object)) throw new Error('proto');
        p.norm2();
    )JS"), 25.0);
    CHECK_EQ(str(vm, R"JS(
        const obj = { n: 10, f() { const g = () => this.n + 1; return g(); } };
        const detached = obj.f;
        obj.f();
    )JS"), "11");
    CHECK_EQ(num(vm, "const o = { _v: 1, get v() { return this._v * 2; }, set v(x) { this._v = x + 1; } }; o.v = 4; o.v;"), 10.0);
    CHECK_EQ(num(vm, "let calls = 0; const getObj = () => { calls++; return {i: 5}; }; let idx = 1; getObj()[idx++] += 10; calls * 100 + idx;"), 102.0);
}

TEST_CASE("js: control flow, labeled loops, switch fallthrough & try/finally override") {
    toy::js::Vm vm;
    CHECK_EQ(num(vm, R"JS(
        let total = 0;
        outer: for (let i = 0; i < 5; i++) {
            for (let j = 0; j < 5; j++) {
                if (j === 2) continue outer;
                if (i === 4) break outer;
                total += i + j;
            }
        }
        total;
    )JS"), 16.0);
    CHECK_EQ(str(vm, R"JS(
        let s = '';
        switch (2) {
            case 1: s += 'a';
            case 2: s += 'b';
            case 3: s += 'c'; break;
            default: s += 'd';
        }
        s;
    )JS"), "bc");
    CHECK_EQ(num(vm, "function f() { try { return 1; } finally { return 2; } } f();"), 2.0);
    CHECK_EQ(str(vm, R"JS(
        let log = [];
        try {
            try { throw new Error('inner'); }
            finally { log.push('fin1'); }
        } catch (e) { log.push(e.message); }
        finally { log.push('fin2'); }
        log.join(',');
    )JS"), "fin1,inner,fin2");
    CHECK_EQ(str(vm, "[...'a😀b'].map((c, i) => i + c).join('|')"), "0a|1😀|2b");
    CHECK_EQ(num(vm, R"JS(
        const custom = { [Symbol.iterator]() { let n = 0; return { next() { return n < 3 ? {value: ++n * 10, done: false} : {done: true}; } }; } };
        let s = 0; for (const v of custom) s += v; s;
    )JS"), 60.0);
}

TEST_CASE("js: Array / String / RegExp / JSON / Math builtins") {
    toy::js::Vm vm;
    CHECK_EQ(num(vm, "[1, 2, 3, 4].filter(x => x % 2 === 0).map(x => x * 10).reduce((a, b) => a + b, 0)"), 60.0);
    CHECK_EQ(str(vm, "['b', 10, 'a', 2].sort().join(',')"), "10,2,a,b");
    CHECK_EQ(str(vm, "[3, 1, 2].sort((a, b) => b - a).join('')"), "321");
    CHECK_EQ(str(vm, "const a = [1, 2, 3, 4, 5]; JSON.stringify([a.splice(1, 2, 9), a]);"), "[[2,3],[1,9,4,5]]");
    CHECK_EQ(str(vm, "[1, [2, [3]]].flat(2).join('-')"), "1-2-3");
    CHECK_EQ(num(vm, "['a', undefined, 3].sort((a, b) => 0).length"), 3.0);
    CHECK_EQ(num(vm, "[1, 2, 3].findLast(x => x < 3);"), 2.0);  // Set not yet required

    CHECK_EQ(num(vm, "'😀'.length"), 2.0);
    CHECK_EQ(num(vm, "'a😀b'.codePointAt(1)"), 0x1F600);
    CHECK_EQ(str(vm, "'  hello  '.trim().toUpperCase().padStart(8, '*')"), "***HELLO");
    CHECK_EQ(str(vm, "'a1b22c'.replace(/(\\d+)/g, '[$&:$1]')"), "a[1:1]b[22:22]c");
    CHECK_EQ(str(vm, "'one two'.replace(/(\\w+) (\\w+)/, (_, a, b) => b + ' ' + a)"), "two one");
    CHECK_EQ(str(vm, "JSON.stringify('a,b;c'.split(/([,;])/))"), "[\"a\",\",\",\"b\",\";\",\"c\"]");
    CHECK(boolean(vm, "/^\\w{3}\\d+$/.test('abc123') && !/^\\w{3}\\d+$/.test('abc')"));
    CHECK(boolean(vm, "/foo(?!bar)/.test('foobaz') && !/foo(?!bar)/.test('foobar')"));
    CHECK_EQ(str(vm, "'aaa'.replace(/a/g, '$$$&')"), "$a$a$a");

    CHECK_EQ(str(vm, "JSON.stringify({b: [1, NaN, undefined, () => 1], a: 'x', skip: undefined})"),
             "{\"b\":[1,null,null,null],\"a\":\"x\"}");
    CHECK_EQ(num(vm, "JSON.parse('{\"n\": [1, 2, 3]}', (k, v) => typeof v === 'number' ? v * 2 : v).n[2]"), 6.0);
    CHECK_EQ(str(vm, "JSON.stringify({x: 1, toJSON() { return 'custom'; }})"), "\"custom\"");
    CHECK_EQ(str(vm, "try { const a = {}; a.a = a; JSON.stringify(a); } catch (e) { e.name; }"), "TypeError");
    CHECK(!vm.execute("JSON.parse('{a:1}')").ok);
    CHECK(boolean(vm, "Object.is(Math.round(-0.5), -0) && Math.round(2.5) === 3"));
    CHECK_EQ(str(vm, "(255).toString(16) + ':' + (1.005).toFixed(2)"), "ff:1.00");
}

TEST_CASE("js: Promise microtasks, async/await CPS (loops, try/catch/finally, expressions)") {
    toy::js::Vm vm;
    run_ok(vm, "var log = [];");
    run_ok(vm, R"JS(
        Promise.resolve(1).then(v => { log.push('p' + v); return v + 1; }).then(v => log.push('p' + v));
        setTimeout(() => log.push('timer'), 0);
        log.push('sync');
    )JS");
    CHECK_EQ(str(vm, "log.join(',')"), "sync");
    vm.drain_microtasks();
    CHECK_EQ(str(vm, "log.join(',')"), "sync,p1,p2");
    vm.run_event_loop(10);
    CHECK_EQ(str(vm, "log.join(',')"), "sync,p1,p2,timer");

    run_ok(vm, "var result = null; var trace = [];");
    run_ok(vm, R"JS(
        const delay = (v, ms) => new Promise(res => setTimeout(() => res(v), ms));
        async function work() {
            let sum = 0;
            for (const n of [1, 2, 3, 4, 5]) {
                if (n === 2) continue;
                const doubled = (await delay(n, 5)) * 2;
                if (doubled > 8) break;
                sum += doubled;
                trace.push('n' + n);
            }
            let i = 0;
            while (await delay(i < 2, 1)) { var stepVal = ++i; }
            try {
                await Promise.reject(new Error('boom'));
                trace.push('unreachable');
            } catch (e) {
                trace.push('caught:' + e.message);
                if (true) { return { sum, stepVal }; }
            } finally {
                trace.push('finally');
            }
            trace.push('after');
        }
        work().then(r => { result = r; trace.push('done'); });
        trace.push('sync-end');
    )JS");
    CHECK_EQ(str(vm, "trace.join(',')"), "sync-end");
    CHECK(vm.run_event_loop(1000));
    CHECK_EQ(str(vm, "trace.join(',')"), "sync-end,n1,n3,n4,caught:boom,finally,done");
    CHECK_EQ(num(vm, "result.sum + result.stepVal"), 18.0);

    run_ok(vm, "var combo = null;");
    run_ok(vm, R"JS(
        Promise.all([Promise.resolve(10), 20, new Promise(r => setTimeout(() => r(30), 20))])
            .then(([a, b, c]) => { combo = a + b + c; });
    )JS");
    vm.run_event_loop(100);
    CHECK_EQ(num(vm, "combo"), 60.0);

    run_ok(vm, "var settled = null; var raced = null; var anyV = null;");
    run_ok(vm, R"JS(
        Promise.allSettled([Promise.resolve(1), Promise.reject('bad')]).then(s => { settled = s; });
        Promise.race([new Promise(r => setTimeout(() => r('slow'), 50)), new Promise(r => setTimeout(() => r('fast'), 5))]).then(v => { raced = v; });
        Promise.any([Promise.reject('x'), Promise.resolve('ok')]).then(v => { anyV = v; });
    )JS");
    vm.run_event_loop(200);
    CHECK_EQ(str(vm, "settled.map(x => x.status).join(',')"), "fulfilled,rejected");
    CHECK_EQ(str(vm, "raced + '/' + anyV"), "fast/ok");
    CHECK(vm.unhandled_rejections.empty());

    // Unhandled rejection reporting.
    run_ok(vm, "Promise.reject(new Error('unhandled-boom'));");
    vm.run_event_loop(0);
    CHECK_EQ(vm.unhandled_rejections.size(), size_t{1});
}

TEST_CASE("js: safe-point mark-sweep GC collects cycles & fuel/stack guards") {
    toy::js::VmLimits lim;
    lim.gc_threshold_bytes = 64 * 1024;  // force frequent safe-point GCs
    lim.max_steps = 200000;
    toy::js::Vm vm(lim);

    auto inf = vm.execute("while (true) {}");
    CHECK(!inf.ok);
    CHECK(inf.error.find("fuel") != std::string::npos);

    auto rec = vm.execute("function f() { return f() + 1; } f();");
    CHECK(!rec.ok);
    CHECK(rec.error.find("Maximum call stack") != std::string::npos);

    run_ok(vm, R"JS(
        var keep = (() => { let secret = 777; return () => secret; })();
        for (let i = 0; i < 4000; i++) {
            const a = { i, name: 'node-' + i };
            const b = { other: a, fn: () => a.i * 2 };
            a.cycle = b;  // unreachable closure cycle every iteration
            if (i % 500 === 0) Promise.resolve(i).then(() => 0);
        }
    )JS");
    vm.drain_microtasks();
    vm.collect_garbage();
    CHECK_EQ(num(vm, "keep()"), 777.0);
    const size_t after_first = vm.heap_object_count();
    run_ok(vm, "for (let i = 0; i < 4000; i++) { const x = { y: {} }; x.y.back = x; }");
    vm.collect_garbage();
    CHECK(vm.heap_object_count() <= after_first + 50);
}

TEST_CASE("js: lexer/parser/VM prefix fuzz stays crash-free") {
    static constexpr std::string_view kProgram = R"JS(
        const obj = { x: [1, 2, 3], fn(a = `v${1}`) { try { return /a+b/.test(a) ? a?.x?.[0] ?? 0 : (() => a)(); } catch (e) { throw e; } finally { obj.y++; } } };
        async function f() { for (let i = 0; i < 3; i++) { await Promise.resolve(i); } return obj.fn('aaab'); }
        f().then(v => console.log(v));
    )JS";
    toy::js::VmLimits lim;
    lim.max_steps = 5000;
    toy::js::Vm vm(lim);
    for (size_t i = 0; i <= kProgram.size(); ++i) {
        auto r = vm.execute(kProgram.substr(0, i), "<fuzz>");
        (void)r;
        vm.drain_microtasks(200);
    }
    CHECK(true);
}

TEST_CASE("js: async CPS torture — await in catch/finally, do-while, switch, Set/Map") {
    toy::js::Vm vm;
    run_ok(vm, "var out = []; var finalVal = null;");
    run_ok(vm, R"JS(
        const ok = v => Promise.resolve(v);
        const bad = v => Promise.reject(v);
        async function torture() {
            let n = 0;
            do {
                n++;
                if ((await ok(n)) < 2) continue;
            } while (await ok(n < 2));
            out.push('do:' + n);
            switch (await ok(2)) {
                case 1: out.push('one'); break;
                case 2: out.push('two');
                default: out.push('def');
            }
            try {
                try {
                    await bad('E1');
                } catch (e) {
                    out.push('c1:' + e);
                    const recovered = (await ok(e + '+R')).toLowerCase();
                    if (recovered === 'e1+r') throw await ok('E2');
                } finally {
                    out.push('f1:' + (await ok('async-fin')));
                }
            } catch (e2) {
                out.push('c2:' + e2);
            }
            try {
                null.x;  // synchronous TypeError inside async try
            } catch (te) {
                out.push(te.constructor.name);
            }
            const s = new Set([1, 2, 2, NaN]);
            const m = new Map([['a', 10], ['b', 20]]);
            return s.size + s.has(NaN) + m.get('b');
        }
        torture().then(v => { finalVal = v; out.push('resolved:' + v); });
    )JS");
    vm.run_event_loop(100);
    CHECK_EQ(str(vm, "out.join('|')"),
             "do:2|two|def|c1:E1|f1:async-fin|c2:E2|TypeError|resolved:24");
    CHECK_EQ(num(vm, "finalVal"), 24.0);
    CHECK(vm.unhandled_rejections.empty());
}
