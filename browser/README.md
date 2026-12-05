# Toy Browser Engine（零依赖 C++20 手写浏览器引擎）

从原始字节流出发，不调用任何现成 HTML/CSS 解析器、DOM、布局、字体光栅化或图像编码库，完整实现
**HTML/CSS → 解析 → 样式计算 → 布局 → 绘制 → 软件光栅化 → PNG 像素缓冲**，并扩展本地/HTTP 资源加载、
自研 JavaScript 解释器、DOM 绑定、事件循环与可交互标签页（前进/后退 + 坐标命中测试）。

- 语言与工具链：C++20，仅依赖 C++ 标准库、POSIX Socket，以及 **Phase 10.1 起作为操作系统能力链接的系统 OpenSSL 3（`libssl`/`libcrypto`，用于桌面/服务器 HTTPS）**；**Android（`__ANDROID__`）下不依赖 OpenSSL**，HTTPS 经 JNI 桥接至系统 Conscrypt `SSLSocket`（见文末 Phase 10.7）；零第三方源码入库。
- 构建要求：`g++ >= 12`（支持 `-fsanitize=address,undefined`）、GNU Make、POSIX 系统、系统 `libssl.so.3`/`libcrypto.so.3` 与 CA 证书库（`ca-certificates`）。有 `libssl-dev` 时直接使用 `<openssl/*.h>`；仅有运行时 `.so.3` 无开发头文件时使用 `src/net/openssl_abi.hpp` 内核对齐 OpenSSL 3.0 ABI 的最小声明并链接 `-l:libssl.so.3 -l:libcrypto.so.3`。`tls:` 测试使用系统 `openssl` CLI 在临时目录生成一次性 EC P-256 测试 CA/证书（退出即删）。
- 调试构建默认开启：`-Wall -Wextra -Wpedantic -Werror -D_GLIBCXX_ASSERTIONS -fsanitize=address,undefined`；`make RELEASE=1`（`-O3 -DNDEBUG`）同样在 `-Werror` 下零告警通过。

## 快速开始

```bash
cd browser

make -j2              # 编译 build/debug/toy_tests 与 build/debug/toy-browser
make test             # 运行全部单元测试（ASan + UBSan + libstdc++ 断言）
make test FILTER=css  # 按测试名子串过滤（dom / html / css / style / layout / paint / net / tls / js / events: / tab:）
make demos            # 依次运行 Phase 1..8 示例，产物写入 out/
make RELEASE=1        # 构建 -O3 优化版本至 build/release/
make bench            # 构建 build/release/toy-bench 并运行 Phase 10.2 基准（--runs=N / --out / --json）
```

CLI 用法：

```text
./build/debug/toy-browser demo <1..8>       # 运行指定阶段示例
./build/debug/toy-browser demo-all          # 运行全部已完成阶段示例
./build/debug/toy-browser inspect-dom <f>   # HTML → DOM 树（可加 --html 输出序列化结果）
./build/debug/toy-browser inspect-css <f>   # CSS → CSSOM（含选择器优先级与全局顺序号）
./build/debug/toy-browser inspect-style <f> # HTML+CSS → 计算后 Style Tree
./build/debug/toy-browser inspect-layout <f> # HTML+CSS → Layout Tree 坐标与盒模型尺寸
./build/debug/toy-browser inspect-paint <f> # HTML+CSS → Appendix E Display List 命令流
./build/debug/toy-browser render <f> [out.png] [--width=N] [--height=N] [--full] # 渲染本地 HTML 文件为 PNG
./build/debug/toy-browser fetch <url> [--ca-file=PEM] [--timeout-ms=N] [--connect-timeout-ms=N] [--root=DIR]
                                      # 抓取 https://（强制 TLS 校验并打印握手日志）/ http:// / 沙箱内 file://
./build/debug/toy-browser render-url <url|file> [out.png] [--root=DIR] [--width=N] [--height=N] \
    [--ca-file=PEM] [--timeout-ms=N] [--click=CSS]... [--advance=MS] [--no-js] [--full]
                                      # Tab 加载（含 JS）→ 点击 → 推进虚拟时钟 → PNG

# Phase 8 交互示例：初始帧 / 命中点击帧 / 异步完成帧 + 跨页导航与 back() 状态保留验证
./build/debug/toy-browser demo 8
./build/debug/toy-browser render-url examples/phase8-app.html out/custom.png \
    --width=800 --height=600 --click='#inc' --click='#inc' --click='#fetch-btn' --advance=200

# Phase 10.1 真实 HTTPS 渲染（系统 CA 校验 + 外链 HTTPS 样式表 + TLS 握手审计日志）
./build/debug/toy-browser fetch https://github.com/
./build/debug/toy-browser render-url https://pypi.org/ out/phase10-1-pypi.png --width=1280 --height=900 --no-js

# Phase 10.2 流水线剖析基准（small/medium/large + 增量内联样式 + GC 规模曲线）
./build/release/toy-bench --runs=5 --out=out/bench.md --json=out/bench.json
```

## 总体架构（Inputs → Stages → Outputs）

```text
                 ┌────────────────── Phase 7 / 10.1: ResourceLoader ───────────────────┐
                 │  file:// (沙箱根目录限制) / http:// GET (非阻塞 poll 超时)            │
                 │  https:// ─▶ TlsSocket (系统 OpenSSL 3: TLS 1.2+, 强制 CA 链 +       │
                 │              DNS/IP SAN 校验, RFC 6066 SNI)                          │
                 │  30x 重定向 (≤5 跳 + 环路检测 + 禁跳 file://) + gzip/deflate          │
                 │  按文档顺序解析 <link rel=stylesheet> 与 @import（含环路检测）        │
                 └───────────────┬──────────────────────────────────┬──────────────────┘
                                 │ HTML bytes                       │ CSS bytes
                                 ▼                                  ▼
┌──────────────────┐   ┌───────────────────┐              ┌───────────────────┐
│ Phase 2: HTML    │   │ HTML Tokenizer    │              │ CSS Tokenizer     │
│ (WHATWG 子集)    │──▶│ + TreeBuilder     │              │ (CSS Syntax L3)   │
└──────────────────┘   │ (AFE + AAA +      │              └─────────┬─────────┘
                       │  foster parenting)│                        ▼
                       └─────────┬─────────┘              ┌───────────────────┐
                                 ▼                        │ Phase 3: CSSOM    │
                       ┌───────────────────┐              │ Selectors/An+B/   │
                       │ Phase 1: DOM      │              │ Specificity/      │
                       │ 代际竞技场 Arena   │              │ Shorthand/@media/ │
                       │ Element/Text/     │              │ Error recovery    │
                       │ Comment/Document  │              └─────────┬─────────┘
                       └─────────┬─────────┘                        │
                                 │ DOM                CSSOM + UA sheet + inline + hints
                                 ▼                                  │
                       ┌────────────────────────────────────────────▼─────────┐
                       │ Phase 4: Style Engine                                │
                       │  • 右向左回溯选择器匹配 (复用于 JS querySelector)      │
                       │  • 层叠: (origin/!important, inline, specificity,     │
                       │    source_order) + var() + initial/inherit/unset/    │
                       │    revert                                            │
                       │  • 继承 + 计算值 (em/rem/v* → px；% 保留至使用值期)   │
                       └──────────────────────────┬───────────────────────────┘
                                                  ▼
                                        ┌───────────────────┐
                                        │ Style Tree        │
                                        └─────────┬─────────┘
                                                  ▼
                       ┌──────────────────────────────────────────────────────┐
                       │ Phase 5: Layout Engine (CSS 2.2 §8–§10)              │
                       │  • LayoutBox (Block / Inline / AnonymousBlock / Text)│
                       │  • 盒模型 + box-sizing + width:auto 约束方程         │
                       │  • 垂直外边距折叠 (§8.3.1)                           │
                       │  • BFC 块流 + IFC 行内流（折行、Strut、基线、对齐）  │
                       └──────────────────────────┬───────────────────────────┘
                                                  ▼
                                        ┌───────────────────┐
                                        │ Layout Tree (x,y) │──▶ out/phase5-layout.txt + 线框图
                                        └─────────┬─────────┘
                                                  ▼
                       ┌──────────────────────────────────────────────────────┐
                       │ Phase 6: Paint & Software Rasterizer                 │
                       │  Layout Tree ─▶ Display List (Appendix E 顺序子集)   │
                       │  RGBA8 源覆盖合成 + 手写 TrueType 解析/字形扫描线 AA │
                       │  + 手写 PNG 编码 (CRC32 / Adler32 / DEFLATE)         │
                       └──────────────────────────┬───────────────────────────┘
                                                  ▼
                                        out/phase6-page.png（RGBA8 像素缓冲）
                                                  ▲
┌─────────────────────────────────────────────────┴───────────────────────────┐
│ Phase 8: JS Engine & Browser Core                                           │
│  JS 词法 → Pratt AST → async/await ANF+CPS 状态机 → 树遍历解释器 + 安全点 GC │
│  DOM Bindings (querySelector/innerHTML/classList/CSSOM style/dataset)       │
│  Event 捕获→目标→冒泡 + 微任务检查点 + 虚拟时钟宏任务                        │
│  三级脏标记（布局输入精确差分跳过重排）+ 历史栈 + 命中点击 → frame0..2 PNG   │
└─────────────────────────────────────────────────────────────────────────────┘
```

## 模块目录

| 阶段 | 目录 / 文件 | 职责 |
| --- | --- | --- |
| 1 | `include/toy/dom/`, `src/dom/` | 代际竞技场 DOM（`NodeId{index,generation}` 防悬垂句柄，非递归遍历/销毁，脏标记） |
| 2 | `include/toy/html/`, `src/html/` | HTML5 分词器、命名/数字字符引用（含 C1 映射）、树构建器（隐式标签、AFE 重建、完整 Adoption Agency、foster parenting、quirks） |
| 3 | `include/toy/css/`, `src/css/` | CSS Syntax L3 分词器、选择器与 An+B 微语法、specificity（`:is`/`:not` 取最大值，`:where` 为 0）、简写展开、`@media`、`calc()` 常量折叠、容错恢复 |
| 4 | `include/toy/style/`, `src/style/` | 右向左匹配器、UA 默认样式表、HTML 表现提示、层叠排序、CSS 变量替换/循环检测、继承与计算值、Style Tree |
| 5 | `include/toy/layout/`, `src/layout/` | 盒模型、匿名块盒、宽度约束方程、外边距折叠、块格式化上下文与行内格式化上下文 |
| 6 | `include/toy/paint/`, `src/paint/` | Display List、RGBA8 光栅器、手写 TTF 解析与二次贝塞尔扫描线抗锯齿、手写 PNG/DEFLATE |
| 7 | `include/toy/net/`, `src/net/` | URL 解析、`file://` 沙箱加载、`http://` GET、样式表依赖按序加载与环路检测 |
| 8a | `include/toy/js/`, `src/js/` | 词法（模板/正则上下文/Unicode 转义）、Pratt+递归下降 AST、`async/await` ANF+CPS 降级、树遍历解释器（TDZ/闭包/原型/异常/逐轮 `let` 环境）、精确安全点 mark-sweep GC、Promise/微任务/虚拟定时器、预算化 UTF-16 RegExp、内建库（Array/String/Set/Map/JSON/Math/Promise） |
| 8b | `include/toy/browser/`, `src/browser/` | `DomBindings`（身份稳定节点包装、CSSOM 内联样式/计算样式、`DOMTokenList`、`dataset`、HTML 片段解析、捕获→目标→冒泡分发、内联 `on*` 作用域链）、`Tab`（导航/外链脚本、生命周期事件、命中测试点击、表单预激活回滚、三级脏标记管线、保留 JS 堆的会话历史） |
| 10.1 | `include/toy/net/tls_socket.hpp`, `src/net/{tls_socket.cpp,openssl_abi.hpp,socket_util.hpp}` | 非阻塞 TLS 1.2+ 客户端（系统 OpenSSL 3）：强制系统 CA + 可选附加私有 CA 校验、DNS 主机名（禁部分通配符）/ IP SAN 校验、RFC 6066 SNI、`poll()` 截止期握手/读写、`TlsHandshakeInfo` 审计日志；`loader.cpp` 以 `Transport`（`PlainTransport`/`TlsTransport`）统一明文与 TLS 字节流，并修复真实 HTTPS 验证中暴露的匿名块非继承尺寸泄漏 bug |

## 与规范的偏差及简化假设（Simplifications）

以下均在对应源码注释中标注规范章节，优先参考 MDN / WHATWG HTML / CSS 2.2：

1. **HTML 解析**
   - `script` 数据状态省略了 script-escaped / double-escaped 子状态（按普通 RAWTEXT 处理）。
   - 表格插入模式（`in table` / `in table body` / `in row` / `in cell`）合并为基于作用域与栈清理的等价实现；未实现 `<template>` 内容与表单 `form` 元素指针的完整重定向边界。
   - SVG / MathML 按普通 HTML 通用元素处理，不做外部语言命名空间与积分点调整。
   - DOCTYPE quirks 判定覆盖常见缺失/畸形 DOCTYPE 与 HTML 4 Transitional 无前缀系统标识启发式，未穷举全部历史 public-id 前缀表。
2. **CSS 解析与样式**
   - 支持 Selectors 3 全部组合器/属性选择器与常用结构/动态伪类及 `:is()`/`:not()`/`:where()`；`::before`/`::after` 解析保留，但暂不生成伪元素盒。
   - `@media` 支持 `all`/`screen`/`print`、`not` 及 `width`/`min-width`/`max-width`/`height` 系列（含 `em`）；暂不支持逗号分隔的多媒体查询列表、`@supports`、`@font-face` 下载。
   - `background` 简写提取 `background-color`（忽略背景图绘制）；`flex`/CSS Grid/多列/浮动与定位（`position`/`float`）不在本玩具引擎布局子集内，`display: flex/grid/table` 退化为块级布局。
3. **计算值与使用值**
   - `em`/`rem`/视口单位在计算值期绝对化为 CSS px；宽度/高度/内外边距的百分比保留至布局期相对包含块解析。
   - `line-height: <number>` 按规范继承乘数；`line-height: <%>` 在计算值期转为绝对 px 后继承（§10.8.1）。
   - `border-*-width` 在样式为 `none`/`hidden` 时直接存储使用值 `0`（与浏览器 `getComputedStyle` 解析值一致）。
   - 自定义属性循环或设为 `initial` 时按 CSS Custom Properties §3 记为 *guaranteed-invalid*：引用它的声明变为 `unset`，不触发 `var()` fallback。
4. **布局（Phase 5）**
   - 支持常规流块级盒（`block`/`list-item`）、非替换行内盒（逐行分片，`box-decoration-break: slice`）、原子 `inline-block`（shrink-to-fit + 独立 BFC）与匿名块盒（匿名块仅承接宿主元素的可继承属性，宿主的 `height`/`min-height`/`max-height`/`width`/边距/边框/内边距绝不二次作用于匿名块——Phase 10.1 真实 HTTPS 页面验证中修复并加入回归测试）。
   - 不支持 `float`、`position`（`relative`/`absolute`/`fixed`）、`clear`、弹性/网格/真实表格布局；替换元素 `<img>` 按指定宽高或替代文本占位，不解码位图。
   - 外边距折叠实现兄弟折叠、透明顶/底边父子穿透、空块自折叠与 BFC 根隔离；暂不含 `clearance`（无浮动）。
   - CJK 断行采用字符级软换行机会加基本行首禁则表，未实现完整 UAX#14 与字典分词；`overflow-wrap: normal`（超长英文单词按规范溢出而不硬切）。
   - 列表标记（`::marker`）按 `outside` 方式悬挂于内容左缘，支持 disc/circle/square/decimal/leading-zero/roman/alpha。
   - 阶段五默认使用 `BuiltinTextMeasurer`（比例对齐 DejaVu Sans 的 ascent/descent 与等宽/CJK 宽度近似）；阶段六接入真实 TrueType 字形宽度后自动替换。

5. **绘制、字体与 PNG（Phase 6）**
   - **Display List**：实现 CSS 2.2 Appendix E 非定位/无浮点子集顺序（根背景传播 → 块背景 → 块边框 → 常规流块子代 → 行盒：行内背景/边框 → underline → overline → 字形与原子 inline-block → line-through）。`body`/`html` 向画布捐出背景后不再二次绘制（防止半透明页面背景被叠深）。
   - **组透明度与可见性**：`opacity < 1` 在离屏预乘 RGBA8 层中合成后一次性乘 alpha 叠回（重叠子元素不互相二次混合）；`visibility: hidden` 仅抑制自身绘制，显式 `visibility: visible` 后代照常绘制。
   - **抗锯齿光栅化**：多边形采用 4× 垂直子采样 + 水平方向解析覆盖率（非零/奇偶环绕）。同颜色边框梯形/双带/虚线段合批为单次覆盖率累加再合成，半透明斜接角无双重混合接缝；暂不支持 `border-radius` 圆角（按直角斜接处理）。
   - **3D 边框配色**：`inset/outset/groove/ridge` 以边框色 `×0.62` 作暗面、`×1.0` 作亮面（UA 允许自定义 3D 明暗算法，CSS Backgrounds 3 §5.2）。
   - **TrueType 子集**：支持 `glyf` 轮廓（简单字形 + 复合字形 XY/点匹配/2×2 变换）、`cmap` format 4/12、`hmtx`、`hhea`、`OS/2`、`post`、`kern` format 0。不执行 TrueType 字节码 hinting（按未微调轮廓抗锯齿，类似 FreeType `FT_LOAD_NO_HINTING`）；不支持 CFF/CFF2（`OTTO`）、可变字体、彩色字体（COLR/CBDT）、复杂文字整形（HarfBuzz 连字/双向 BiDi/上下文变形）。系统无 italic/oblique 字面时采用 `0.2` 基线剪切合成斜体；所有已加载字体均不覆盖某码点时绘制 `.notdef`（gid 0）豆腐框。
   - **PNG / DEFLATE**：编码输出 8-bit RGBA（color type 6，非隔行），逐行在 None/Sub/Up/Average/Paeth 五种滤波器中以有符号绝对差之和最小自适应选择；DEFLATE 使用 128 KiB 环形缓冲哈希链 LZ77（合法 32 KiB 最大距离上限 `kWindow - 262`、32 字节内部采样、1 步懒惰匹配）+ 固定 Huffman 编码，逐块比较固定 Huffman 与 stored block 并惰性落盘更小者（Phase 10.2 后编码耗时约降 3.5–4.6×，以约 +1.6% PNG 体积换取速度，解码像素逐位不变）。测试附完整 inflate（stored/fixed/dynamic Huffman）解码器用于位精确往返校验，已与系统 `zlib` 双向交叉验证。

6. **网络与资源加载（Phase 7 / 10.1）**
   - **URL**：按 RFC 3986 §5（参考解析、点段消除、unreserved 百分号解码与十六进制大写规范化）+ WHATWG 特殊 scheme 反斜杠/同 scheme 无 `//` 规则处理 `http://`、`https://`、`file://`；拒绝带 `userinfo`（`user:pass@host`）的 URL 及 `javascript:`/`data:` 等 scheme。
   - **`file://` 沙箱**：URL 路径解码后经 `weakly_canonical` 规范化，强制限制在 `LoadOptions::file_sandbox_root` 内（拦截 `..`、`%2e%2e`、符号链接逃逸与 NUL 字节）；远端 `file://host/...` 一律拒绝；目录 URL 自动读取 `index.html`。
   - **HTTP/1.1**：仅实现无状态 `GET`（`Connection: close`），非阻塞 `connect` + `poll()` 连接超时与**总传输硬截止期**；支持跳过 `1xx`  interim 响应、`Transfer-Encoding: chunked`（含 chunk 扩展与 trailer，增量流式解码）、`Content-Length` 与 EOF 分帧；支持 `Content-Encoding: gzip`（RFC 1952，校验 FHCRC/CRC32/ISIZE）与 `deflate`，解压受 `max_body_bytes` 上限保护。
   - **HTTPS / TLS（Phase 10.1）**：`TlsSocket` 封装系统 OpenSSL 3 的 `SSL_CTX`/`SSL`，最低协议版本 TLS 1.2，禁用 TLS 压缩与重协商。**证书链与主机名/IP 校验强制开启且无任何关闭开关**：默认 `SSL_CTX_set_default_verify_paths()` 加载系统 CA，`LoadOptions::ca_file`（CLI `--ca-file`）仅用于在系统 CA **之外追加**私有 PKI 根证书；DNS 主机名使用 `SSL_set1_host` + `X509_CHECK_FLAG_NO_PARTIAL_WILDCARDS` 校验 dNSName SAN，IP 字面量使用 `X509_VERIFY_PARAM_set1_ip_asc` 校验 iPAddress SAN；DNS 主机名通过 SNI 发送（按 RFC 6066 §3 去除末尾根点），IP 字面量不发送 SNI。非阻塞握手/读/写全部受 `poll()` + `steady_clock` 绝对截止期约束；对端未发 `close_notify` 直接断 TCP 时记为 `unclean_eof`，`Content-Length`/`chunked` 截断仍由 HTTP 分帧层严格拒绝。每次 HTTPS 连接（含校验失败与多跳重定向）记录协议版本、密码套件、证书 CN/签发者/SAN、`verify_result` 与握手耗时，输出至 `FetchResult::tls_handshakes` 与页面 `load_log()`。TLS 之上仅协商 HTTP/1.1（不发送 ALPN h2）；暂不支持会话恢复/0-RTT、OCSP/CRL 吊销检查、客户端证书。
   - **重定向**：支持 `301/302/303/307/308`，默认最多 5 跳并检测环路；允许 `http`↔`https` 跳转（分别受 `LoadOptions::allow_http` / `allow_https` 控制）；**禁止跳转到 `file://` 或其他非 HTTP(S) scheme**（防止开放重定向器窃取本地文件）。不支持 Cookie、持久连接复用、HTTP/2、代理与缓存。
   - **样式表依赖图**：`<link rel>` 按空白 token 识别 `stylesheet`（跳过 `alternate` 与 `disabled`）；支持文档首个 `<base href>`；`@import` 以**所在样式表 URL** 为基准递归原位展开（保证被导入规则先于导入表自身规则参与层叠），带媒体条件的 `@import` 及 `<link media>`/`<style media>` 统一转为结构化 `MediaRule` 在样式阶段求值；普通规则之后的 `@import` 按规范忽略；采用祖先链环路检测（合法菱形导入仍按各自位置生效），默认限制深度 ≤16、总表数 ≤256。
   - **字符编码**：HTML/CSS 按 UTF-8（自动剥离 UTF-8 BOM）解析；未实现 Windows-1252 / GBK 等 legacy 编码嗅探与转码。

7. **JavaScript、DOM 绑定与 Tab（Phase 8）**
   - **JS 语言子集**：实现 `let`/`const`/TDZ、闭包与原型链、解构/展开/默认参数、箭头函数、`?.`/`??`、模板字符串、`for-of`/`for-in`、标签语句、`try/catch/finally`、`switch`、`Set`/`Map`（SameValueZero + 插入序墓碑）、`Array`/`String`（UTF-16 码元索引与关系比较，`for-of` 按码点迭代，WTF-8 保留孤立代理项）、`JSON`/`Math`/`Promise`（含 `all`/`allSettled`/`race`/`any`）。**不支持** `class` 语法（可用构造函数 + 原型）、生成器 `function*`/`yield`、`Proxy`、`BigInt`、ES Module `import/export`（`type="module"` 按经典脚本执行）、完整 `Date`/时区/`Intl` 以及 `with` 语句语法；非构造调用的 `this` 统一按非严格模式装箱/回退全局对象。
   - **`async/await` 实现**：仅对含 `await` 的 `async` 函数体执行 ANF + 显式续体状态机降级（`__toyAwait` 挂起，`__resolve__`/`__reject__` 恢复，`throw_target` 保证挂起恢复后的 `throw` 仍进入词法 `catch`/`finally`）；无 `await` 的 `async` 函数同步执行并包装 Promise。`eval` 统一按间接 `eval` 在全局环境执行（不捕获调用点词法环境）。
   - **RegExp 与资源护栏**：手写回溯正则支持捕获、反向引用 `\1`–`\9`、正/负先行断言、字符类、贪婪/惰性量词与 `gimsuy`，按起始位置限制 250k 步防灾难性回溯（不支持后行断言与命名捕获）。GC 为精确 mark-sweep，仅在最外层调用深度归零（`DepthGuard`）的安全点回收；默认单脚本 500 万步燃料、调用深度上限 128、字符串上限 16 MiB、数组上限 100 万元素。
   - **DOM / CSSOM**：
     - `querySelectorAll` / `childNodes` / `children` / `getElementsBy*` 返回**静态** JS `Array` 快照而非实时 `NodeList`/`HTMLCollection`。
     - `getBoundingClientRect()` 为元素全部已布局分片视觉边框盒的并集（相对滚动视口）；`getComputedStyle()` 为实时只读视图，返回计算值（如 `width: auto` 返回 `"auto"` 而非已用像素）。
     - `window === globalThis`；未实现 `window[id]` 命名访问、Shadow DOM、`MutationObserver`、`Range`、`DocumentFragment`；`innerHTML` 支持 `table`/`tbody`/`tr`/`td` 上下文包装，插入的 `<script>` 不执行（符合 HTML 规范）。
     - `<input>` 的 `value` IDL 属性直接映射内容属性（不区分 dirty value flag），表单控件内部文本光标不绘制；DOM 异常名（如 `HierarchyRequestError`）复用 `Error` 原型并覆写 `.name`。
   - **事件与事件循环**：支持 window→target 捕获、`AT_TARGET` 先捕获后冒泡、向上冒泡、`once`/`capture`/`passive`、分发中移除跳过与新增快照语义、`handleEvent` 对象；内联 `on*` 属性按 `document → form? → element` 对象环境链编译，返回 `false` 触发 `preventDefault()`。每次脚本与监听器返回后执行微任务检查点；`setTimeout`/`setInterval`/`queueMicrotask`/`performance.now()` 全部由**虚拟时钟**驱动；`<script async/defer>` 按文档顺序同步执行，无 XHR/`fetch()`。
   - **Tab 历史与增量管线**：
     - 跨文档导航创建独立 `Page`（DOM + 独立 `js::Vm` realm）；`back()`/`forward()` 直接切换存活 `Page`，完整保留 JS 堆与 DOM（不重新请求，不模拟 bfcache 淘汰/`pagehide`/`pageshow`）。同文档 `#fragment` 与 `pushState`/`replaceState` 原地更新当前条目 URL 并触发 `hashchange`/滚动，不复制独立 realm。
     - 三级脏标记：结构/文本变更 → `kLayout`；属性/类名/动态伪类 → `kStyle`；纯滚动不改动 Display List，通过 `RenderView::offset_y = -scroll_y` 零拷贝重绘保留帧（Phase 10.6 起不再深拷贝平移整条 Display List）。
     - **保留帧表面、双哈希脏矩形差分与零拷贝渲染（Phase 10.6）**：每个 `Page` 持有容量复用的 `Bitmap frame`；`Tab::render_ref()` 返回帧表面的只读引用（`Tab::render()` 保持按值拷贝兼容），尺寸/滚动/DisplayList 均未变或视觉差分为空时直接命中缓存（0 次光栅化）。DisplayList 在 `push` 时同步生成 40 B `PaintItemMeta`（紧包围盒 + 双 64-bit 字段哈希 + 栈/多边形原点敏感标志），仅 DisplayList 变化时以 LCP/LCS 收敛变更区间、按组作用域合并旧/新脏盒（面积超过画面 45% 或结构失配回退全帧），随后仅在脏矩形内清空并以 `meta` 预剔除重放，与全量重绘逐像素一致。
     - **内联样式 LCA 子树就地重算（Phase 10.2）**：同一轮 JS 仅修改若干元素的内联 `style`（`style.xxx` / `setProperty` / `cssText` / `setAttribute("style", ...)`）时，累积这些元素的最近公共祖先（LCA），复用缓存的 `AuthorStyles`（`RuleSet`），在现有 `StyleTree` 上仅就地重算 LCA 子树（`restyle_subtree_in_place`），并与全量路径共用同一套布局输入精确比对（`same_text_layout_inputs` / `same_element_layout_inputs`）：布局输入不变则跳过重排，变化则重排。当作者样式表含 `[style]` 选择器、子树内任一节点 `display:none` 剪枝状态翻转、混杂非内联变更，或存在未经 `DomBindings` 通知的直接 C++ DOM 变更（由 `Document::mutation_epoch()` 捕获）时，安全回退为全量重建；对完全同值的重复写入直接短路（0 次样式构建）。尚未实现增量局部重排（几何变化仍整树重排）。
     - 脚本/监听器内触发的导航按回调深度延迟至最外层 JS 栈退出后执行（避免栈上 `Page` 自毁），连续脚本导航上限 16 跳防死循环。

## Phase 10.2 性能剖析与热点优化

`include/toy/util/profile.hpp` 提供可选线程局部 `PipelineProfile`（无活跃 `ScopedSession` 时仅一次 TLS 指针判空，逐元素/逐字形路径零时钟读取），分别统计 `html_parse` / `css_parse` / `style_rules` / `style_compute`（内嵌 `selector_match`）/ `layout` / `display_list` / `rasterize` / `png_unpremul` / `png_encode`（内嵌 `deflate`）/ `js_exec`（内嵌 `gc`）及规则候选/命中/层叠胜出计数。`toy-bench` 生成确定性的 small（451 DOM 节点 / 68 规则）、medium（4339 / 518）、large（43219 / 2018）页面，同时输出渲染像素 `CRC32` 与全部布局盒几何的 FNV-1a `layout_hash`。

主要优化（`-O3`，1280×2400，best-of-5，`out/phase10-2-baseline.json` → `out/phase10-2-final.json`）：
- **样式匹配与层叠**：右端主语 `RuleSet` 分桶（`#id > .class > tag > *`，`:is()`/`:where()`/`:not()` 安全回退通用桶）+ 128-bit 祖先 Bloom 过滤（零假阴性）；`ElementData` 维护 `id`/`class` 去重 span 缓存；UA 样式表静态 `RuleSet`；默认关闭 `cascade_log` 物化（胜计数仍由 profiler 记录）。
- **PNG / DEFLATE**：按滤波器特化的无分支预测循环、32-bit 位写出器、128 KiB 环窗 LZ77、8 字节 Adler-32 累加与惰性 stored-block 选择。
- **字体与光栅化**：TTF 字形/步宽/字距（开放寻址 kern 表）与 `FontManager` 字体选择缓存、ASCII 整形快路径、保守裁剪剔除（文本保留基线上下 2em/1em 余量）、`LayoutTree::reserve` 与 DisplayList 预分配。
- **JS / VM**：`PropertyTable` ≤8 属性线性存储、第 9 属性惰性构建异构哈希索引（擦除至 ≤4 回落线性）；`interned_` / `error_ctors` / `EnvObj::vars` / `custom_properties` 异构 `string_view` 查找消除临时 `std::string`；跨 GC 周期复用 `gc_worklist_` 容量（100k 存活对象平均/最大停顿由 46.06 / 69.96 ms 降至 32.46 / 47.70 ms）。
- **内联样式增量**：LCA 子树就地 restyle + 同值写入短路；large 页单节点变色样式阶段 **0.025 ms**（全量重建约 134 ms），整次更新（含 DisplayList + 光栅化）52.9 ms，0 次重排。

| 页面 | 优化前总耗时 (ms) | 优化后引擎总耗时 (ms) | 加速比（引擎阶段和） | 样式计算 (ms) 前 → 后 | PNG 编码 (ms) 前 → 后 | pixel_crc32 / layout_hash |
|---|---:|---:|---:|---:|---:|---|
| small | 239.97 | 76.08 | 3.15× | 2.99 → 0.92 | 215.58 → 46.65 | 逐位一致 |
| medium | 369.25 | 119.71 | 3.08× | 81.09 → 8.89 | 232.73 → 57.01 | 逐位一致 |
| large | 3287.58 | 347.17 | **9.47×** | 2805.57 → 150.66 | 230.13 → 61.03 | 逐位一致 |

### Phase 10.3 像素导出、PNG 自适应滤波与光栅化内层优化

- **PNG 行滤波（输出字节完全不变）**：Paeth 预测器改为无分支三元选择（SSE2 自动向量化）；有符号残差绝对值改写为无符号 `min(d, 0 - d)`（`psubb`+`pminub`+`psadbw` 向量化）；512 字节分块早停（部分和 `>= best_score` 即放弃该滤波器，因仅接受严格更小，选择结果逐字节不变）；相邻行完全相同快路径（区分全零行选 `None`、非零重复行选 `Up`，保持严格 `<` 平局规则）；滤波缓冲与 zlib 头内联消除 12 MiB 清零及压缩流二次拷贝。`png_encode`（best-of-5）由 10.2 的 46.65 / 57.01 / 61.03 ms 进一步降至约 22.0 / 39.4 / 35.1 ms，PNG 体积保持 167.00 / 337.23 / 337.23 KiB 逐字节一致。
- **像素导出与光栅化**：`Bitmap::to_straight_rgba` 以 8 像素（32 字节）为单位检测全不透明（直接 `memcpy`）/ 全透明（写零）块，混合块回退精确除法，并支持复用输出缓冲（`png_unpremul` 由 ~11.0 ms 降至 **1.70 / 1.81 / 1.87 ms**）；不透明矩形/掩码全覆盖像素使用 4 字节打包写入；`kFillRect` 纳入保守裁剪剔除；`GlyphCache` 增加 1024 项直接映射 L1（`clear()` 同步失效）；`draw_border` / `fill_polygons` / `rasterize_edges` 复用 `thread_local` 缓冲并以 span 批处理消除逐边框堆分配（斜接覆盖率的全部浮点表达式保持逐字不变）。
- 新增 PNG 逐行滤波暴力对拍（解压 IDAT 核对滤波类型与残差）、混合 alpha 8 像素导出与复用缓冲、GlyphCache L1/`clear()` 回归测试；debug ASan/UBSan 与 `-O3 -Werror` 均 **124 passed / 0 failed / 6243 assertions**。

| 页面 | 10.2 引擎总耗时 (ms) | 10.3 引擎总耗时 (ms) | 相对最初基线加速比 | raster (ms) | unpremul + PNG 编码 (ms) |
|---|---:|---:|---:|---:|---:|
| small | 76.08 | 44.18 | 5.43× | 12.91 | 23.70 |
| medium | 119.71 | 91.92 | 4.01× | 27.32 | 41.18 |
| large | 347.17 | 322.42 | **10.20×** | 26.82 | 36.97 |

### Phase 10.4 样式计算热点：自定义属性 CoW、声明位图剪枝与双端 Bloom 过滤

依据 10.3 `--runs=5` 热点（large 页 `style_compute` 144 ms + `style_rules` 6.5 ms，其中 `selector_match` 77.01 ms、`rules_tested` 657,530）：

- **自定义属性 Copy-on-Write（`ComputedStyle::custom_properties`）**：large 基准含 250 条 `.tone-N { --chip: ... }` 规则，使每个非匹配元素仍因祖先继承的自定义属性 map 按值拷贝 1–2 个条目而分摊数千万次 `std::string` 构造/析构。现改为 `std::shared_ptr<const CustomPropertyMap>` 指针共享：无本节点自定义属性胜出且非 `revert`/`revert-layer` 时 O(1) 引用计数共享父节点 map（空 map 为 `nullptr`，`custom_props()` 返回只读空表）；仅当本节点确有自定义属性胜出项时才以父表为基底分配私有 `const` map。顺带修正继承回填舍入损失：`font-style: oblique` 不再退化为 `italic`，10 个可继承 longhand 与自定义属性统一通过 `copy_inherited_from()` 预填。
- **声明位图（`uint64_t declared`）按需计算**：42 个 longhand 一一映射 bit，Steps A–D 中未声明对应属性的节点跳过 `length_px` / 字体大小重解析 / 边框宽度与颜色推导；当未声明 `border-*-width` 但声明了非 `none/hidden` 的 `border-*-style` 时，仍按规范计算为 `medium`（3px），未声明 `border-*-color` 时保持 `currentcolor`。
- **主语自身 Bloom + 精确属性等值键 + 两段式 compound 匹配**：
  - 在 128-bit 祖先 Bloom 之外，为 `ElementData` 计算 `element_self_bloom`，并在 `BucketedSelector` 中预计算 `selector_required_self`（右端 compound 的必需 id / class / tag / 属性名 / 精确 `[attr="v"]`），在 `RuleSet::for_each_candidate` 内先做 128-bit 位与过滤，零分配剔除不匹配候选。
  - `[attr="v"]`（精确且不带 `i` 标志）以 `ascii_lower(name) + 0xFF + exact_value` 零分配双 FNV-1a 键同时注入主语自身 Bloom 与祖先 Bloom（`~=`/`i` 标志仍仅注入属性名键）。
  - `matches_compound` 拆为两段：先检查全部 tag / id / class / 属性简单选择器，全部通过后再求值伪类（`:hover` / `:nth-child` / `:is()` 等）。
  - large 页 `rules_tested` 由 **657,530 → 190,920**（−71.0%），`selector_match` **77.01 → 24.49 ms**。
- **基准产物目录修正**：`toy-browser demo-all` 会清空并重建 `out/`，因此基准报告改存 gitignored `bench-results/`，并新增 `tools/verify_bench.py`（内嵌优化前 small/medium/large 的 `pixel_crc32` 与 `layout_hash` 常量，一键校验任意报告位精确一致）。
- **回归测试**：扩展祖先/主语 Bloom 差分对拍（`[k="a b"]` 精确与 `~=`、`i` 标志、多类名主语、`setAttribute`/`removeAttribute` 后 RuleSet 匹配与全量遍历完全一致）及 CoW 共享/私有分离、`oblique` 继承、声明位图边框默认值、`revert` 擦除后回退 `var(--x, 44px)`、guaranteed-invalid 传播测试（保持引擎 `substitute_vars` 既定 IACVT→`unset` 语义）。Release `-O3 -Werror`（0 警告）与 Debug ASan/UBSan + `_GLIBCXX_ASSERTIONS` 均 **125 passed / 0 failed / 6311 assertions**，`make RELEASE=1 demos` rc=0。

以下为无并行构建争用的 `--runs=5`（`bench-results/phase10-4-final.{md,json}`，1280×2400，best-of-5）：

| 页面 | 10.3 引擎总耗时 (ms) | 10.4 引擎总耗时 (ms) | 相对最初基线 (239.97 / 369.25 / 3287.58 ms) | 样式阶段 (ms) 10.3 → 10.4 | `rules_tested` 10.3 → 10.4 | pixel_crc32 / layout_hash |
|---|---:|---:|---:|---:|---:|---|
| small | 44.18 | **42.52** | 5.64× | 0.92 → 0.67 | 1,102 → 823 | 逐位一致 (`0x8033f29e` / `0xb3813fc8a5431a90`) |
| medium | 91.92 | **64.58** | 5.72× | 8.98 → 4.11 | 23,358 → 10,405 | 逐位一致 (`0xa00510af` / `0x300df05094d79f7c`) |
| large | 322.42 | **198.39** | **16.57×** | 150.15 → 62.78 | 657,530 → 190,920 | 逐位一致 (`0xaa77f257` / `0x9f96c850f5e42987`) |

large 页增量更新（同次 best-of-5）：全部价格变色 **199.44 → 113.03 ms**（样式+规则 **134.33 → 62.83 ms**，0 次重排）；单节点变色 **52.90 → 35.36 ms**（样式 **0.022 ms**）；100 次同值写入 **18.08 ms**（0 次样式构建）。下一热点：large 初始布局 **47.47 ms**、DisplayList 构建 **10.28 ms**，以及增量更新中的全画布光栅化（large 单节点更新总耗时 35.36 ms 中光栅化占约 18 ms）。

### Phase 10.5 布局树构建、行内格式化（IFC）、字体族 CoW 与 DisplayList 复用

依据 10.4 `--runs=5` 热点（large 页 `layout` **47.47 ms** / 106,033 盒，`display_list` 初始 **10.28 ms**、增量 **18.97 ms**）。新增非重叠子计时 `layout_box_tree_ms` 与顶层 `layout_ifc_ms`（递归 inline-block 深度保护，不重复计时；当无活跃 `ScopedSession` 时仅一次 TLS 判空）。细分实测显示布局耗时约 83% 在 IFC（含原子 inline-block 内部 BFC），其中每行临时 vector 分配、行片段物化、重复字体度量解析与盒拷贝占主导；`getrusage` 实测单次 large 全流程约 10 万次 minor page faults（大缓冲反复 `mmap`/`munmap` 触发内核清零缺页）。

- **盒树构建（`layout_box_tree`）**：
  - `contains_block_descendant` 复用同一 `BoxBuildScratch::dfs` 栈（消除每个行内元素的临时 `vector` 堆分配），`expand_for_block` 接收已计算的 `has_block_descendant`，不再对同一子树重复扫描。
  - `LayoutBox::tag` 由 `std::string`（32 B）改为指向 `LayoutTree` 内部 `unique_ptr<std::string>` 驻留池的 `std::string_view`（16 B，跨 `LayoutTree` move 地址稳定，单盒 240→224 B 且省 6.6 万次字符串构造）。
  - 盒树构建期一次性记录 `LayoutBox::has_inline_children`，替代 `chain_of` / `layout_block_interior` / `intrinsic_block` 中对子盒的重复线性扫描；`LayoutTree::style_of` 非空 `style_node` 快路径内联到头文件。
- **BFC / IFC 排版**：
  - 全部 `add_box(lvalue)` 改为原地 `LayoutTree::new_box()`（直接在 `boxes_` 尾部单次构造，消除“栈上零初始化 224 B → 按值传参拷贝 → move 入 vector”三次写入）；`layout_block_interior` 不再拷贝整个 `children` vector；`build_and_layout` 入口按 `6 × style_nodes` 一次性预留容量，消除盒树与 IFC 中途扩容搬移数十 MB 盒数组。
  - 列表项序号改为父块流式循环 O(1) 递推 `next_ordinal`（与原 `tree_.style_of(sib).display == kListItem` 判定逐字一致），消除长列表 `place_list_marker` 的 O(N²) 前序兄弟重扫。
  - `Atom` 由拥有 `std::string` 改为 `(source_box, source_offset, text_len, synthesized)` 切片描述（合成空白/制表符指向静态 8 空格字面量），既零字符串分配又彻底免疫 `boxes_` 扩容时 SSO 地址变化；`LineItem` 持有 `const Atom*` 并将未使用的 `x`、`shift_up` 及冗余 `FontMetrics` 移除（112→64 B），`OpenFrag` 移除未读字段（80→16 B）。
  - 按 IFC 深度的 `std::deque<IfcScratch>` 复用 `atoms` / `inline_roots` / `line` / `open_stack` / `frags` 缓冲（`deque` 保证嵌套 inline-block 触发池增长时外层引用稳定）；`shift_subtree` / 末行基线查找 / 首行查找复用非重入成员栈。
  - 按 `StyleNodeId` 记忆化 `InlineMetrics`（`FontManager::select` + TTF 度量 + half-leading）、空格步宽与 `vertical-align: baseline` 标志；Latin 词扫描对 ASCII 字节走无 UTF-8 解码快路径（停止字符集与原码点循环完全一致）。
- **字体族 CoW 与 DisplayList 构建**：
  - 新增不可变值语义 `style::FontFamilyList`（`shared_ptr<const vector<string>>`，空指针表示默认 `{"DejaVu Sans","sans-serif"}`，零默认堆分配；相等比较先比指针）。`ComputedStyle` 继承与 `StyleNode` 拷贝由深拷贝字符串 vector 降为单次引用计数；`TextPaintStyle::font_families` 直接共享同一 `shared_ptr`，消除非文本 `DisplayItem` 的默认 vector 堆分配与文本项深拷贝；`DisplayList` 预留由 `2×boxes`（39 MB）收敛为 `boxes`。
  - 新增容量复用接口 `build_and_layout_into` 与 `build_display_list_into`：`Tab` 在已持有 `LayoutTree` / `DisplayList` 时原地 `clear()` 重建，保留底层 ~27 MB / ~20 MB 缓冲，存活页增量更新不再反复 `mmap`/`munmap`。
- **回归测试（+5 项）**：`FontFamilyList` 默认值/`shared()` 非空/`TextPaintStyle` 往返保留 `DejaVu Sans`（覆盖无 `font-family` 声明页面回退 bug）；4 层嵌套 inline-block 撑大 IFC 池时外层 atom/片段不悬垂且 move 后驻留 tag 稳定；混合兄弟/匿名块列表序号、`pre-wrap` 制表符展开与 `has_inline_children` 语义；`layout_box_tree + layout_ifc <= layout_ms` 遥测上界；DOM 缩小再增长后 `build_*_into` 复用容量且与全新构建几何/像素/调试输出完全一致。Release `-O3 -Werror`（0 警告）与 Debug ASan/UBSan + `_GLIBCXX_ASSERTIONS` 均 **130 passed / 0 failed / 6463 assertions**，`make RELEASE=1 demos` rc=0。

以下为 `--runs=9`（`bench-results/phase10-5-final.{md,json}`，1280×2400，best-of-9；注：共享宿主机存在 ±20% 邻居噪声，同轮以未改动的 `selector_match` 归一化校验，large `layout/selector_match` 由 10.4 的 1.88 降至 **1.38**）：

| 页面 | 10.4 引擎总耗时 (ms) | 10.5 引擎总耗时 (ms) | 相对最初基线 | `layout` (ms) 10.4 → 10.5 | 初始 `display_list` (ms) 10.4 → 10.5 | pixel_crc32 / layout_hash |
|---|---:|---:|---:|---:|---:|---|
| small | 42.52 | **32.81** | 7.31× | 0.33 → 0.15 | 0.06 → 0.03 | 逐位一致 (`0x8033f29e` / `0xb3813fc8a5431a90`) |
| medium | 64.58 | **64.49** | 5.73× | 3.17 → 1.79 | 0.85 → 0.36 | 逐位一致 (`0xa00510af` / `0x300df05094d79f7c`) |
| large | 198.39 | **183.05** | **17.96×** | 47.47 → 32.31 | 10.28 → 8.60 | 逐位一致 (`0xaa77f257` / `0x9f96c850f5e42987`) |

large 页存活 Tab 增量更新（10.4 → 10.5）：全部价格变色 **113.03 → 85.46 ms**（其中 DisplayList 重建 **18.97 → 6.43 ms**，−66.1%，0 次重排）；单节点变色 **35.36 → 20.56 ms**（样式 **0.017 ms**，其余主要为 DisplayList 重建与全画布光栅化）；100 次同值写入 **18.08 → 14.47 ms**。下一阶段（10.6）针对单节点/局部变色仍需整条 DisplayList 重建（~4–6 ms）与整帧 1280×2400 光栅化（~15–18 ms）以及滚动时整条 DisplayList 深拷贝进行脏矩形与零拷贝滚动优化。

### Phase 10.6 保留帧表面、双哈希元数据脏矩形、零拷贝滚动与原地 DisplayList 重建

依据 10.5 末尾热点：存活 Tab 上即使只改一个 `.price` 颜色，仍需重建整条 DisplayList（~6.4 ms）并重新分配 + 全画布光栅化 1280×2400 帧（~14 ms，单节点合计 **20.56 ms**，100 次同值写入 + 一次 `render()` 仍需 **14.47 ms**）；滚动时还会深拷贝整条 DisplayList（~53k 项，含字符串）逐项平移 `y`。

- **保留帧表面与零拷贝读取**：
  - `Bitmap::reset(w, h, clear)` 在容量足够时原地 `resize` 并复用底层缓冲，避免每帧 12.29 MiB（全页更大）`mmap`/`munmap` 与内核清零缺页；新增 `Bitmap::clear_rect` 按整行/子行 4 字节模式填充仅清理脏矩形。
  - `Page` 持久持有 `frame` + `painted_meta`/`spare_meta` 乒乓快照（复制进上一帧留下的空闲容量再 `swap`，稳态 0 次堆分配），以 `dl_generation` + 尺寸 + `full_page` + 有效滚动量判定缓存命中。
  - 新增 `Tab::render_ref(full_page)` 返回 `const Bitmap&`（`render()` 仍按值返回拷贝，`save_png` 与基准直接读取引用并复用 `thread_local` 像素导出缓冲）。无变更再次渲染、或元数据差分为空（如仅改动未参与绘制的字段 / 完全被裁剪的内容）时 0 次光栅化（`Stats::cached_frame_hits`）。
- **零拷贝滚动（`RenderView`）**：`render_display_list` 接受 `RenderView{offset_y, clip_to_rect, clip_x0..y1}`，直接在光栅入口以 `dy = offset_y` 平移图元并映射整数像素对齐偏移；滚动不再复制或改写 DisplayList。
- **融合式 40 B `PaintItemMeta` 与双哈希 LCP/LCS 脏矩形**：
  - `DisplayList::push` 内联调用 `summarize`，在发射图元的同一遍内计算紧整数包围盒（无 libm 的 `fast_floor_i32`/`fast_ceil_i32`，文本含字形余量、列表标记/破图指示使用实际 32 边形/对角线范围）以及双 64-bit FNV 字段哈希（`h1` 几何/字体/文本指针与长度，`h2` 颜色/边框/透明度等）；`kMetaStackOp`/`kMetaStackPush`/`kMetaOriginPoly` 与哈希挤入 `flags` 高位（`h1`/`h2` 偏移后仍保持 40 B）。删除旧第二 `DisplayList` 拷贝（large 页省约 10 MB 与 53k 次字符串/图元拷贝）。
  - `compute_meta_damage(prev_meta, next_dl, fonts, w, h, offset_y)`：尺寸或项数不一致回退全帧；否则双哈希比对求公共前缀 `lcp` 与后缀 `lcs`，中段 `[lcp, n-lcs)` 若不含栈操作则直接折叠旧/新包围盒，若含 `kPushClip`/`kBeginOpacity`/弹栈则对整条列表做一次线性组扫描（覆盖公共后缀中未变但属于变化组的子项），把每个开启作用域的子项并集计入组盒；栈深/类型失配安全回退全帧。
  - 面积 `>= 45%` 画面时回退全帧；滚动（`offset_y` 非整像素或裁剪原点移动）时若中段涉及斜边多边形/列表标记等 `origin` 敏感图元（或未加载字体时的文本度量）同样回退全帧，保证扫描线起点 `floor(max(min_y, clip.y0))` 与多边形相位逐位一致；`kFillRect`/`kDrawLine` 已证明整数裁剪不变，无需回退。
  - 光栅前先用 `PaintItemMeta` 包围盒与脏矩形求交剔除（`render_display_list` 对 `kBeginOpacity` 从 `layer_pool` 取离屏缓冲并 `reset` 复用容量，局部帧仅 `clear_rect` 清理组基底区域）。
  - `DisplayList::begin_rebuild(reserve)` / `finish_rebuild()` 原地覆盖旧槽位（复用 `DisplayItem::text` 堆容量并跳过 5 万+ 次析构/构造往返），`ensure_layout` 重排后同样保留 DisplayList 容量。
- **随机对拍暴露并修复的三个真实边界问题**（均有回归覆盖）：
  1. **`Canvas::blit_mask` 空裁剪 1px 越界读写**：`Rect::intersect` 对不相交矩形返回位于 `(max(x), max(y))` 的零宽/高矩形，其小数坐标经 `floor..ceil` 会张成 1 像素跨度并在位图外 `blend_pixel`（Debug ASan 在旧测试中偶发捕获，取决于向量容量）。现统一 `if (vis.is_empty()) return;` 并将跨度钳制到位图边界（对一切非空合法裁剪为恒等操作）；`composite_bitmap` 同样增加空裁剪早退。
  2. **仅组属性（`opacity` / `clip`）变化时组盒为空**：`kBeginOpacity`/`kPushClip` 自身包围盒为空，旧/新子项未变时位于公共后缀，仅扫描中段会漏算组盒。现遇栈操作即全列表累积开启组盒。
  3. **交叉/不平衡裁剪-透明度流穿透脏矩形**：根画布原以 `push_clip(view_clip)` 注入脏区，若流中 `kPopClip` 多于 `kPushClip`（或与 `kBeginOpacity`/`kEndOpacity` 交叉）会弹掉脏区裁剪并把离屏未清理区域合成到脏区外。现 `Canvas` 增加不可弹出的 `base_clip_`（`set_base_clip`，栈空 `pop_clip` 回到 `base_clip_` 而非整幅），且 `kEndOpacity` 合成时临时压入组的 `base_clip`；对正常平衡嵌套流每步恒等，对任意畸形流可归纳保证脏区外零写入、脏区内与全量渲染逐字节一致。同时在 `DisplayItem::rect` 注释中明确文本项行片段盒契约（全量光栅剔除与 `meta` 共同依赖该盒包住整段文本推进宽度）。
- **遥测与回归测试（+5 项）**：新增 `PipelineProfile::damage_diff_ms`（`rasterize_ms` 子项）、`Tab::Stats::{cached_frame_hits, dirty_rect_rasters}`，基准 MD/JSON 输出 `single DL / single dmg / single raster / single partial / no-op rasters` 及顶层 `"incremental"` 数组。新增 `Bitmap reset/clear_rect`（含收缩-增长容量复用与 2309 项子矩形校验）、`render_ref` 缓存/失效语义、零拷贝滚动（与同滚动量新 Tab 视口及全页渲染逐像素一致）、真实 DOM 20 步对抗序列（opacity/border/visibility/class/DOM 结构/重排回退，173 项逐像素对拍）以及 90 轮 × 3 模式（含整像素/半像素滚动与交叉/不平衡栈）随机 DisplayList 差分对拍。Release `-O3 -Werror`（0 警告）与 Debug ASan/UBSan + `_GLIBCXX_ASSERTIONS` 均 **135 passed / 0 failed / 8979 assertions**，`make RELEASE=1 demos` rc=0。

以下为 1280×2400 `--runs=9`（`bench-results/phase10-6-final.{md,json}`，best-of-9，`tools/verify_bench.py` 全部 `crc=OK hash=OK`）。注：共享 2-vCPU 宿主机存在明显邻居争用窗口，large 初始加载中未改动的 `style`/`raster` 同步上涨；因此同时给出与 10.5（`c599226` 独立构建）**6 轮交错 A/B（各 `--runs=3`，12 次运行 CRC/hash 全部逐位一致）逐项最小值**：

| 页面 | 10.5 引擎总耗时 (ms) | 10.6 `--runs=9` (ms) | 10.6 交错 A/B min (ms) | 相对最初基线（按 A/B min） | pixel_crc32 / layout_hash |
|---|---:|---:|---:|---:|---|
| small | 32.81 | 31.84 | — | 7.53× | `0x8033f29e` / `0xb3813fc8a5431a90` |
| medium | 64.49 | 61.62 | — | 5.99× | `0xa00510af` / `0x300df05094d79f7c` |
| large | 183.05 | 196.48（争用窗口） | 187.72（10.5 同窗 187.10） | **17.51×** | `0xaa77f257` / `0x9f96c850f5e42987` |

初始加载中 `summarize` 已融合进 `push`（无第二遍扫描），large `display_list` 交错最小值 8.50 → 9.39 ms（+0.89 ms，占总初始耗时 <0.5%），用以换取后续每次局部更新省掉整帧光栅化与第二次 DisplayList 拷贝。

large 页存活 Tab 增量更新（10.5 `--runs=9` vs 10.6 6 轮交错 A/B min / `--runs=9`）：

| 指标 (large) | 10.5 | 10.6 A/B min | 10.6 `--runs=9` | 变化 |
|---|---:|---:|---:|---|
| 单节点变色总耗时（JS + restyle + DL + 光栅） | 20.562 ms | **9.073 ms** | 11.086 ms | **2.27×** 加速（A/B min） |
| — 单节点样式+规则 | 0.017 ms | 0.020 ms | 0.022 ms | LCA 就地重算，0 次重排 |
| — 单节点 DisplayList 原地重建 | 未单列（同页 DL 6.425 ms） | 6.872 ms | 8.381 ms | 融合 `summarize`，复用槽位/字符串容量 |
| — 单节点光栅化（含差分） | 未单列（全帧，按同页 DL 折算 ~14.1 ms） | **0.976 ms** | 1.200 ms | **~14.4×**，仅重绘约 248×101 脏矩形 |
| — ↳ 其中 `damage_diff` | — | 0.364 ms | 0.424 ms | 约 5.3 万项双哈希 LCP/LCS |
| 100 次同值写入 + `render_ref` | 14.470 ms | **0.310 ms** | 0.374 ms | **46.7×**（0 样式构建，0 光栅化） |

---

## Phase 10.7 — 公网浏览加固与 Android（Code on the Go）集成

在 Phase 1–10.6 之上，本轮把引擎从「本地文件 / 回环测试」推进到**真实公网 HTTP/HTTPS 浏览**，并完成 Android App（纯框架 Java UI + CMake/JNI）集成与多编译器、多 ABI 真实构建验证。

### 公网加载与请求安全

- **HTTP/1.1 + HTTPS**：支持 30x 重定向链（跨 scheme 跟随、`http`→`https` 升级、跳数上限与循环检测）、`Content-Length` / `chunked`（含 trailers）、`gzip` / `deflate` / `identity` 解压（复用自研 RFC 1951 INFLATE）、1xx 临时响应跳过、外链 `<link rel="stylesheet">` 与递归 `@import`（含循环/深度/预算保护）。
- **TLS 安全不变量**：桌面走 OpenSSL 3（`SSL_VERIFY_PEER` + `SSL_set1_host`/`X509_VERIFY_PARAM_set1_ip_asc`，无通配符部分匹配，最低 TLS 1.2，禁压缩与不安全重协商，IP 字面量不发 SNI）；Android 走系统 Conscrypt `SSLSocket`（`setEndpointIdentificationAlgorithm("HTTPS")`，仅启用 TLS 1.2 / 1.3，系统默认 `X509TrustManager` 优先，显式提供额外 PEM 时回退 `TrustAnchor` + `PKIXParameters` + `CertPathValidator("PKIX")` 完整路径校验）。**两端均不存在「跳过证书/主机名校验」开关**。
- **请求头定制与防注入**：`LoadOptions::{user_agent, accept_language}` 可注入移动端/桌面端 UA 与语言偏好（如 `zh-HK,zh;q=0.9,en;q=0.8`）；发送前剥离 `CR`/`LF`/`NUL` 并 trim，空 UA 回退 `ToyBrowser/0.10 (+cpp20)`，杜绝 CRLF 请求头注入；默认 `Accept: text/html,application/xhtml+xml,text/css;q=0.9,*/*;q=0.5`。
- **`<link>` 每文档抓取去重且保序**：`DocumentLoader::populate_from_html` 以 `url.without_fragment()` 为键缓存 `FetchResult`，同一文档重复出现的 `<link>`（如 GitHub turbo-frame 重复样式表或仅 `#fragment` 不同）只发起一次网络请求，但仍在每个 DOM 位置追加 `ExternalSheet`，严格保持 CSS 层叠源顺序（`<link a> → <style> → <link a>` 中第二次 `a` 仍覆盖 `<style>`）。
- **导航失败语义**：`Tab::navigate` 在 DNS/TLS/超时/协议错误时返回 `false`，保留当前页面与历史栈，并把具体原因（含逐跳 `TlsHandshakeInfo::summary()`：协议、加密套件、SNI、verify 结果、证书 CN/签发者/SAN、握手毫秒数）写入 `page_errors()` / `load_log()`；HTTP 非 2xx（如 404/500）按真实浏览器行为渲染响应体并在日志中标注状态码。

### Android 平台适配

- **TLS 传输分离**：`tls_socket.cpp` 仅在 `!__ANDROID__` 编译；公共的 `TlsHandshakeInfo::summary()` 拆入 `tls_info.cpp`；新增 `tls_socket_android.cpp`，通过 `JNI_OnLoad` 注册的 `JavaVM*` 调用 `com/example/cn/ToyTlsSocket`（`connect`/`write`/`read`/`close`/`providerDescription`）。Java 侧内置 RFC 2253 `CN=` 解析（处理引号与反斜杠转义），不使用 Android 缺失的 `javax.naming.ldap.*` 与 Java 9+ 才有的 `Provider.getVersionStr()`。
- **NDK ≤ r27 浮点 `std::from_chars` 缺失修复（`include/toy/util/number.hpp`）**：Android NDK r25–r27 的 libc++ 18 未提供 `<__charconv/from_chars_floating_point.h>`。`parse_css_number_exact` 在完整标准库上继续调用 `std::from_chars`；在缺失它的 libc++（或定义 `TOY_FORCE_FALLBACK_FROM_CHARS=1`）上使用 **`strtod_l` + 一次性 `"C"` locale**：
  - < 128 字符的数字使用栈缓冲，零堆分配、与 locale 无关、IEEE-754 round-to-nearest；
  - 不用 `istringstream`/`num_get`（libc++ `num_get` 对任何 `ERANGE` 均置 `failbit`，会误杀合法非零 subnormal）；
  - 上溢至 `inf` 与**非零尾数**下溢至 `±0.0` 按 `from_chars` 的 `result_out_of_range` 处理（`0e400` / `-0e-400` 仅看 `e/E` 前尾数，保留精确带符号零）。
- **Android 字体（`.ttc` / CJK 回退）**：
  - `TrueTypeFont::load_faces_from_{file,memory}` 支持 `.ttc` 多字面（最多 32 面，文件上限 96 MiB，表记录按 TTC 文件绝对偏移解析，所有字面共享同一份只读字节）；`FontManager` 默认扫描 `/system/fonts`、`/system/font`、`/product/fonts`、`/vendor/fonts`。
  - `name` 表优先 Typographic Family（ID 16）回退 RIBBI Family（ID 1），Windows UTF-16BE 完整解码（含 surrogate pair，中文/非 ASCII 字族名不再被截空）。
  - 纯字族名 `name()` 与文件名 `file_alias()` 分离：generic 分类（sans/serif/mono）与主匹配（+80）只用真实字族名，文件名仅作次级匹配（+40），避免 `MonospaceOnly.ttc`、`Roboto-Regular.ttf` 等文件名中的词污染分类；`script_fallback`（−40）同时参考字族名与文件名（`cjk`/`fallback`/`emoji`/`symbols`），保证拉丁文本优先 Roboto/Noto Sans，CJK 经 `select_for_codepoint` 精确回退。
- **JNI 与 App 层（仓库根 `app/`）**：
  - `app/src/main/cpp/toy_jni.cpp` 实现 `ToyEngine` 全部 21 个 native 方法 + `JNI_OnLoad`；进程级共享 `FontManager`；所有入口捕获 C++ 异常（绝不让异常穿越 JNI 边界导致 ART abort）；字符串经 `js::u16_to_utf8` / `js::utf8_to_u16`（带 U+FFFD 替换）走 `GetStringChars`/`NewString`，避免 Modified UTF-8 对 supplementary 字符（emoji）的截断。
  - `nativeRender` 直接读取 `Tab::render_ref(false)` 的预乘 RGBA8，按行（尊重 `AndroidBitmapInfo::stride`）组装预乘 `0xAARRGGBB` `uint32_t` 写入 `AndroidBitmap_lockPixels`，无需 unpremultiply 且无红蓝通道互换；尺寸不符返回 `1` 由 Java 重建 Bitmap 重试。
  - `app/src/main/cpp/toy_jni.map` version script + `--exclude-libs` + `-fvisibility=hidden` 将动态导出严格收敛为 **22 个符号**（`JNI_OnLoad` + 21 个 `Java_com_example_cn_ToyEngine_*`），连 `-frtti` 下 libc++ 模板的 `WEAK` typeinfo 也全部本地化（`tools/verify_android_so.py` 校验 `GLOBAL` + `WEAK` 0 泄漏）。
  - App 使用纯 `android.*` 框架 UI（零 AndroidX / Material / Kotlin 依赖，绕开 Code on the Go 本地 Maven 版本强制 pin 冲突）：地址栏搜索/域名补全、前进/后退/刷新、「⋮」`PopupMenu`（引擎主页 / 1080px 桌面模式 / JS 开关 / 加载与 TLS 诊断日志 / 整页 PNG 导出 / 引擎与证书信息）、错误重试面板、底部实时遥测栏；专用 `HandlerThread` 串行执行所有引擎调用并合并高频滚动渲染。

### 本轮真实构建与验证记录

| 验证项 | 工具链 / 配置 | 结果 |
| --- | --- | --- |
| 单元测试（桌面 GCC Debug） | `g++` `-O1 -g -D_GLIBCXX_ASSERTIONS -fsanitize=address,undefined -Werror` | **139 passed / 0 failed / 17,156 assertions** |
| 单元测试（强制 NDK `strtod_l` 路径） | 同上 + `-DTOY_FORCE_FALLBACK_FROM_CHARS=1` | **139 passed / 0 failed / 17,156 assertions**（4,000 组随机十进制 + subnormal/溢出/`±0` 边界与 `from_chars` `bit_cast<uint64_t>` 逐位一致） |
| 单元测试（桌面 Clang + libc++） | Clang/libc++（LLVM 21）ASan + UBSan `-Werror` | **139 passed / 0 failed / 17,156 assertions** |
| Release bit-exact（默认 & `strtod_l` 路径） | `-O3 -DNDEBUG` + `tools/verify_bench.py` | small/medium/large `pixel_crc32` 与 `layout_hash` **ALL EXACT**（`0x8033f29e` / `0xa00510af` / `0xaa77f257` 等全部不变）；`make RELEASE=1 demos` rc=0 |
| Android CMake 原生库（3 ABI） | 真实 CMake + Ninja + NDK r27 官方 `android.toolchain.cmake`，API 26，`c++_static`，`-Werror` | **`arm64-v8a` / `armeabi-v7a` / `x86_64` 各 40 TU 编译 + 链接全部 0 警告 0 错误**（arm64 strip 后约 **2.2 MB**） |
| Android ELF / JNI 符号闭合 | `python3 tools/verify_android_so.py` | 3 ABI 均 **22 个精确导出、0 C++ 符号泄漏（含 WEAK）**；126 / 126 / 129 个 UND 符号 **100% 由 API 26 系统库提供** |
| Android Java 编译 | 真实 OpenJDK `javac` + Android 36 `android.jar` API | `MainActivity` / `BrowserView` / `ToyEngine` / `ToyTlsSocket` **0 errors / 0 warnings** |
| 真实公网抓取渲染 | `./build/release/toy-browser render-url` | `https://pypi.org/` TLS 1.3 验证通过 + 3 个外链 CSS 实时加载渲染；`http://github.com/` 301→HTTPS 200；`https://github.com/` 200（539 KB HTML） |

复验 Android `.so`（NDK 构建产物生成后）：

```bash
SYS="$ANDROID_NDK_ROOT/toolchains/llvm/prebuilt/linux-x86_64/sysroot/usr/lib/aarch64-linux-android/26"
python3 tools/verify_android_so.py \
  --so ../app/build/intermediates/cmake/debug/obj/arm64-v8a/libtoybrowser.so \
  --java ../app/src/main/java/com/example/cn/ToyEngine.java \
  --sys-lib-dir "$SYS"
```
