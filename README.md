# Toy Browser（`cn`）— 零依赖 C++20 公网浏览器引擎 + Android 客户端

本仓库包含一套**从原始字节流手写、零第三方浏览器/解析器源码**的 C++20 浏览器引擎（[`browser/`](browser/README.md)），以及直接嵌入该引擎（**不使用系统 WebView**）的 Android 公网浏览器应用（[`app/`](app/)）。

> 初始提交 `4ffc40b8` 上传的 Code on the Go 模板压缩包 `cn.7z` 已解包为标准 Gradle 工程并替换为浏览器客户端；原始压缩包仍保留在 Git 历史 `4ffc40b8` 中。

## 功能概览

- **真实公网浏览**：直接输入 `https://...` / `http://...` 网址，或输入裸域名（自动补全 `https://`）/ 搜索关键词（跳转 Bing）。支持 30x 重定向（含 `http`→`https`）、`chunked`、`gzip`/`deflate` 解压、外链 `<link rel="stylesheet">` 与 `@import`。
- **强制 TLS 校验**：HTTPS 强制证书链 + 主机名/SAN 校验（TLS 1.2 / 1.3），**无跳过校验开关**；过期、自签名、域名不匹配证书会被明确拒绝并在诊断日志中给出原因。
- **自研渲染与交互管线**：HTML → DOM、CSS → CSSOM → Style Tree（RuleSet 哈希 + 128-bit Bloom）→ Layout（常规流 / inline / inline-block / IFC）→ Retained Display List → 预乘 RGBA8 软件光栅化（TrueType 轮廓 + `.ttc` 多字面 + CJK 按码点回退）；自研 ES2020 子集 JS VM + DOM 绑定 + 事件循环 + 会话历史（后退/前进保留各自 DOM 与 JS realm）；保留帧表面 + 双哈希脏矩形增量重绘 + 零拷贝滚动。
- **Android 原生 UI（纯框架组件）**：地址栏、后退/前进/刷新/前往、「⋮」菜单（引擎主页、1080px 桌面模式切换、JS 开关、加载 / TLS 诊断日志、整页 PNG 导出、引擎与证书信息）、加载失败重试面板、长按链接预览、底部实时管线遥测栏；专用 `HandlerThread` 串行调用引擎并合并滚动帧。

## 技术栈与构建配置

| 项目 | 当前配置 |
| --- | --- |
| 引擎语言 | C++20（`-Wall -Wextra -Wpedantic -Werror`，零第三方 C++ 源码入库） |
| Android 客户端语言 | Java 17（仅 `android.*` / `javax.net.ssl.*` / `java.*`，**零 AndroidX / Material / Kotlin 依赖**） |
| Android Gradle Plugin (AGP) | `9.3.1`（配套目标 IDE：**Code on the Go `C-r-1102-1744`**） |
| Gradle Wrapper | `9.6.1` |
| 包名 / applicationId | `com.example.cn`（启动器名称：`Toy Browser`） |
| compileSdk / targetSdk | `36` |
| minSdk | **`26`（Android 8.0+）** —— 已与 NDK API 26 系统库做全量未定义符号闭合校验 |
| NDK / CMake | 未硬编码版本号，自动使用本机/IDE 已安装的 NDK（3 ABI 全量编译已在 **NDK r27** 实测；手机端 **Code on the Go NDK r28 `28.2.13676358` + CMake 3.22.1** 的 `CMAKE_HOST_SYSTEM_NAME=Android` 宿主识别已在 `CMakeLists.txt` 的 `project()` 前自动适配，并用同版真实 CMake 3.22.1 复现验证 `Configuring/Generating done`）；要求 NDK r25+、CMake 3.22.1+ |
| C++ STL / ABI | `ANDROID_STL=c++_static`（单个自包含 `libtoybrowser.so`，无需打包 `libc++_shared.so`）；默认 `arm64-v8a`、`armeabi-v7a`、`x86_64` **三 ABI 均已真实编译链接通过** |
| TLS 后端 | 桌面：系统 OpenSSL 3；**Android：系统 Conscrypt `SSLSocket`（经 `ToyTlsSocket` JNI 桥，无 OpenSSL 打包依赖）** |

## 目录结构

```text
.
├── browser/                        # 零依赖 C++20 浏览器引擎（完整架构/各阶段说明见 browser/README.md）
│   ├── include/toy/                # html / css / dom / style / layout / paint / net / js / browser / util
│   ├── src/                        # 引擎全部 39 个实现 TU（含 tls_info.cpp、tls_socket_android.cpp）
│   ├── tests/                      # 139 个单元/对拍测试（17,156 条断言）
│   └── tools/
│       ├── cli.cpp                 # toy-browser CLI（render-url 可直接渲染公网 URL 为 PNG）
│       ├── bench.cpp               # toy-bench 性能基准
│       ├── verify_bench.py         # 校验 small/medium/large 渲染 CRC32 与布局哈希逐位一致
│       └── verify_android_so.py    # 校验 Android .so JNI 导出表面（含 WEAK）与 minSdk 系统符号闭合
├── app/
│   ├── build.gradle.kts            # AGP 9.3.1 + externalNativeBuild(CMake) + 可选 release 签名
│   ├── proguard-rules.pro          # 保留 ToyEngine / ToyTlsSocket JNI 类与方法
│   └── src/main/
│       ├── AndroidManifest.xml     # INTERNET 权限、cleartext HTTP 允许（HTTPS 仍强制校验）
│       ├── cpp/
│       │   ├── CMakeLists.txt      # 直接编译 ../../../../browser/src/*.cpp + toy_jni.cpp
│       │   ├── toy_jni.cpp         # 21 个 ToyEngine JNI 方法 + JNI_OnLoad + AndroidBitmap 帧拷贝
│       │   └── toy_jni.map         # 导出白名单 version script（仅 22 个 JNI 符号，0 C++ 泄漏）
│       ├── java/com/example/cn/
│       │   ├── MainActivity.java   # 浏览器主界面、导航/错误/菜单、HandlerThread 调度与滚动合并
│       │   ├── BrowserView.java    # 按 CSS 视口缩放绘制 Bitmap、点击/长按/滚动/惯性 fling
│       │   ├── ToyEngine.java      # native API 声明（加载 libtoybrowser.so）
│       │   └── ToyTlsSocket.java   # Conscrypt SSLSocket 桥（TLS 1.2/1.3 + HTTPS 端点识别 + PKIX）
│       └── res/                    # 启动图标、纯框架 Material.Light.NoActionBar 主题、应用名
├── gradle/wrapper/                 # Gradle 9.6.1 Wrapper（含 gradle-wrapper.jar）
├── build.gradle.kts / settings.gradle.kts / gradle.properties
└── release.properties.example      # Release 签名模板（真实 release.properties / *.keystore 已被 .gitignore 排除）
```

## 在 Code on the Go（`C-r-1102-1744`）上构建与真机测试

1. 在 Code on the Go 中打开完整解压后的仓库根目录（确保 `app/` 与 `browser/` 保持同级——`CMakeLists.txt` 通过相对路径引用 `browser/`）。若构建脚本输出 `ToyBrowser: removed IDE-scaffolded template path ...`，说明它已自动清掉 IDE 新建向导生成的抽屉模板残留，属正常现象。
2. **检查并修复手机端 NDK 架构（关键）**：CotG 自带的 `ndk/28.2.13676358` 若报 `/bin/sh: .../linux-x86_64/bin/clang++: not executable: 64-bit ELF file`，说明里面装的是桌面 x86_64 编译器，ARM64 手机无法运行。打开 CotG 的 **Terminal（终端）**，执行：
   ```bash
   cd /storage/emulated/0/CodeOnTheGoProjects/cn
   bash scripts/install-cotg-ndk-aarch64.sh
   ```
   该脚本会下载**同版本号 `28.2.13676358`（r28c）的原生 ARM64 Bionic NDK**（约 140 MiB，校验 SHA-256），把旧 x86_64 NDK 移到 `~/ndk-28.2.13676358-x86_64-backup`（不影响 AGP 版本识别），**不改动已可用的 CMake 3.22.1**。
3. **建议真机首次编译前**在 `gradle.properties` 中把最后一行改为 `toyArm64Only=true`（去掉 `#`）：只编译 `arm64-v8a`（40 个 C++20 TU 只编一次，比 3 ABI 快约 3 倍）。若此前 CMake 失败过，可先清理缓存：`rm -rf app/.cxx`。
4. 在 IDE 终端（或 Build 菜单）执行：
   ```bash
   ./gradlew :app:assembleDebug
   ```
   产物：`app/build/outputs/apk/debug/app-debug.apk`。安装到手机后打开 **Toy Browser**，主页 `https://toy.home/` 提供 Wikipedia（含中文 CJK 页面）、GitHub、MDN、Bing、example.com、neverssl（HTTP 对照）等一键实测入口，以及本机 JS 计数 + LCA 增量样式 + 脏矩形重绘按钮。
4. 若某站点无法打开，点右上角 **「⋮」→「加载 / TLS 诊断日志」**，可查看每一跳的 HTTP 状态、重定向链及 TLS 协议 / 加密套件 / SNI / 证书 CN / SAN / 验证错误。
5. Release 签名（可选）：`cp release.properties.example release.properties` 并填入本机 keystore 路径与密码后执行 `./gradlew :app:assembleRelease`。切勿提交 `release.properties` 或 `*.keystore` / `*.jks`。

> **关于 `com/example/cn/ui/`（Gallery/Home/SlideshowFragment）报错**：Git 分支中**不存在**这些文件。若全新下载后磁盘上仍出现它们（并伴随 `:app:processDebugNavigationResources`），说明 Code on the Go 在该目录执行了「新建项目（Navigation Drawer 模板）」脚手架。请**先在文件管理器/终端完整解压 ZIP**，再在 IDE 中选择 **Open（打开已有项目）** 指向解压目录，不要对同一路径执行 New Project；若已生成模板文件，直接删除 `app/src/main/java/com/example/cn/ui/` 即可。

> **关于沙箱内的 Gradle/APK 打包**：当前云端验证沙箱仅放行 `github.com` / `pypi.org` / `registry.npmjs.org` 等域名，且无本地 JDK/Gradle 缓存，无法访问 `services.gradle.org` 与 `dl.google.com` 下载 Gradle 发行版与 AGP，因此最终 APK 组装需在 Code on the Go / Android Studio 本机执行。在此之前，C++ 原生库（3 个 ABI）、JNI 符号闭合、全部 Java 源码（真实 `javac` + Android 36 `android.jar`）与全部 XML 资源均已在沙箱内用真实工具链逐一编译/解析通过（详见下表）。

## 已完成的真实编译与回归验证

| 验证项 | 结果 |
| --- | --- |
| 桌面 GCC Debug（ASan + UBSan + `_GLIBCXX_ASSERTIONS`，`-Werror`） | **139 passed / 0 failed / 17,156 assertions** |
| 桌面 GCC Debug + `-DTOY_FORCE_FALLBACK_FROM_CHARS=1`（实测 Android NDK ≤ r27 的 `strtod_l` 数值路径） | **139 passed / 0 failed / 17,156 assertions**；4,000 组随机十进制 + subnormal/溢出/`±0` 边界与 `std::from_chars` **逐位（`bit_cast<uint64_t>`）零差异** |
| 桌面 Clang + libc++（LLVM 21，ASan + UBSan，`-Werror`） | **139 passed / 0 failed / 17,156 assertions** |
| Release `-O3`（默认路径 & `strtod_l` 路径）`verify_bench.py` + `demos` | small/medium/large `pixel_crc32` 与 `layout_hash` **ALL EXACT**；demos rc=0 |
| Android NDK r27 官方 `android.toolchain.cmake` + 真实 CMake/Ninja（API 26，`c++_static`，`-Werror`） | **`arm64-v8a` / `armeabi-v7a` / `x86_64` 各 40 TU 编译 + 链接 0 警告 0 错误**；arm64 strip 后 `libtoybrowser.so` 约 **2.2 MB** |
| `browser/tools/verify_android_so.py`（3 ABI） | 每个 `.so` 均精确导出 **21 个 JNI 方法 + `JNI_OnLoad`，0 个 C++ 符号泄漏（含 `WEAK`）**；126 / 126 / 129 个 UND 符号 **100% 由 API 26 系统库提供** |
| Java 源码（真实 OpenJDK `javac` + Android 36 `android.jar`） | **0 errors / 0 warnings**（修复了桌面 JDK 不会暴露的 `javax.naming` 缺失、`Provider.getVersionStr()` 缺失等 Android 专属问题） |
| 真实公网抓取渲染（CLI `render-url`） | `https://pypi.org/` TLS 1.3 验证通过并实时加载 3 个外部 CSS 渲染；`http://github.com/` 301→HTTPS 200；`https://github.com/` 200（539 KB HTML；其静态资源域 `github.githubassets.com` 不在沙箱白名单内，被代理断开并如实报错） |

## 已知能力边界

- 布局实现 CSS 2.2 常规流 / inline / inline-block / 浮动与定位子集，**尚未实现 Flexbox / CSS Grid**；JS 为自研 ES2020 子集（不含 `class` 语法糖、`async/await`、完整 `fetch`/XHR 网络 API 等）。因此重度依赖现代框架的站点（如 GitHub 完整交互、部分 SPA）排版/脚本与 Chromium 会有差异；文档型与常规站点（如 PyPI、Wikipedia、example.com 等）可直接公网读取正文、样式与链接。
- `<img>` 当前绘制为带替代文本/破图指示的替换元素占位（尚未实现 JPEG/WebP 解码与 `<img>` 网络图片加载）；PNG 编解码器已完整实现并用于截图导出与测试。

引擎内部架构、Phase 1–10.7 全部优化细节与 CLI 用法见 **[`browser/README.md`](browser/README.md)**。
