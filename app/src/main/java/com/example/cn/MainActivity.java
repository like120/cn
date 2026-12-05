package com.example.cn;

import android.annotation.SuppressLint;
import android.app.ActionBar;
import android.app.Activity;
import android.app.AlertDialog;
import android.graphics.Bitmap;
import android.graphics.Color;
import android.os.Build;
import android.os.Bundle;
import android.os.Environment;
import android.os.Handler;
import android.os.HandlerThread;
import android.os.Looper;
import android.text.TextUtils;
import android.util.DisplayMetrics;
import android.view.KeyEvent;
import android.view.Menu;
import android.view.MenuItem;
import android.view.View;
import android.view.ViewGroup;
import android.view.WindowInsets;
import android.view.WindowManager;
import android.view.inputmethod.EditorInfo;
import android.view.inputmethod.InputMethodManager;
import android.widget.Button;
import android.widget.EditText;
import android.widget.FrameLayout;
import android.widget.LinearLayout;
import android.widget.PopupMenu;
import android.widget.ProgressBar;
import android.widget.ScrollView;
import android.widget.TextView;
import android.widget.Toast;
import android.window.OnBackInvokedCallback;
import android.window.OnBackInvokedDispatcher;
import java.io.File;
import java.io.UnsupportedEncodingException;
import java.net.URLEncoder;
import java.text.SimpleDateFormat;
import java.util.Date;
import java.util.Locale;
import java.util.concurrent.atomic.AtomicBoolean;
import java.util.regex.Pattern;

/**
 * Public-internet browser front-end for the C++20 Toy Browser engine.
 *
 * All native calls run serially on a dedicated HandlerThread; scroll renders are coalesced so a
 * fast fling never queues dozens of stale rasterizations.
 */
public final class MainActivity extends Activity implements BrowserView.Listener {
    private static final String HOME_URL = "https://toy.home/";
    private static final String MOBILE_UA =
            "Mozilla/5.0 (Linux; Android 14; Mobile) AppleWebKit/537.36 (KHTML, like Gecko) "
                    + "Chrome/126.0.0.0 Mobile Safari/537.36 ToyBrowser/1.0";
    private static final String DESKTOP_UA =
            "Mozilla/5.0 (X11; Linux x86_64) AppleWebKit/537.36 (KHTML, like Gecko) "
                    + "Chrome/126.0.0.0 Safari/537.36 ToyBrowser/1.0";
    private static final Pattern DOMAIN_PATTERN =
            Pattern.compile("^(localhost|([a-zA-Z0-9-]+\\.)+[a-zA-Z]{2,})(:[0-9]{1,5})?(/.*)?$");
    private static final Pattern IPV4_PATTERN =
            Pattern.compile("^([0-9]{1,3}\\.){3}[0-9]{1,3}(:[0-9]{1,5})?(/.*)?$");

    private static final int MENU_HOME = 1;
    private static final int MENU_MODE = 2;
    private static final int MENU_JS = 3;
    private static final int MENU_LOGS = 4;
    private static final int MENU_SAVE_PNG = 5;
    private static final int MENU_ABOUT = 6;

    private final Handler mainHandler = new Handler(Looper.getMainLooper());
    private final AtomicBoolean renderScheduled = new AtomicBoolean(false);

    private HandlerThread engineThread;
    private Handler engineHandler;
    private long tabHandle;
    private int engineWidth = 390;
    private int engineHeight = 800;
    private boolean desktopMode;
    private boolean jsEnabled = true;
    private boolean destroyed;
    private volatile double pendingScrollY = -1.0;
    private double currentMaxScroll = 0.0;
    private String currentInputUrl = HOME_URL;
    private boolean loading;
    private long generation;
    private OnBackInvokedCallback backCallback;

    private LinearLayout rootLayout;
    private EditText urlInput;
    private Button backButton;
    private Button forwardButton;
    private Button reloadButton;
    private ProgressBar progressBar;
    private BrowserView browserView;
    private TextView statusBar;
    private LinearLayout errorPanel;
    private TextView errorText;
    private ScrollView logPanel;
    private TextView logText;

    @Override
    protected void onCreate(Bundle savedInstanceState) {
        super.onCreate(savedInstanceState);
        engineThread = new HandlerThread("toy-browser-engine");
        engineThread.start();
        engineHandler = new Handler(engineThread.getLooper());

        buildContentView();
        applySystemBarInsets();
        installBackHandling();

        String initialUrl =
                savedInstanceState != null ? savedInstanceState.getString("url", HOME_URL) : HOME_URL;
        if (TextUtils.isEmpty(initialUrl)) initialUrl = HOME_URL;
        currentInputUrl = initialUrl;
        urlInput.setText(HOME_URL.equals(initialUrl) ? "" : initialUrl);
        urlInput.setHint("输入网址或搜索（默认 https://）");
    }

    private void buildContentView() {
        rootLayout = new LinearLayout(this);
        rootLayout.setOrientation(LinearLayout.VERTICAL);
        rootLayout.setBackgroundColor(Color.rgb(241, 245, 249));
        rootLayout.setFitsSystemWindows(false);

        // Navigation bar: back / forward / reload + URL input + Go.
        LinearLayout navBar = new LinearLayout(this);
        navBar.setOrientation(LinearLayout.HORIZONTAL);
        navBar.setGravity(android.view.Gravity.CENTER_VERTICAL);
        int pad = dp(6);
        navBar.setPadding(pad, pad, pad, pad);
        navBar.setBackgroundColor(Color.WHITE);

        backButton = makeNavButton("◀", "后退", v -> goBack());
        forwardButton = makeNavButton("▶", "前进", v -> goForward());
        reloadButton = makeNavButton("⟳", "刷新", v -> reload());
        navBar.addView(backButton);
        navBar.addView(forwardButton);
        navBar.addView(reloadButton);

        urlInput = new EditText(this);
        urlInput.setSingleLine(true);
        urlInput.setTextSize(14f);
        urlInput.setSelectAllOnFocus(true);
        urlInput.setImeOptions(EditorInfo.IME_ACTION_GO);
        urlInput.setInputType(
                android.text.InputType.TYPE_CLASS_TEXT
                        | android.text.InputType.TYPE_TEXT_VARIATION_URI);
        urlInput.setPadding(dp(10), 0, dp(10), 0);
        urlInput.setOnEditorActionListener(
                (v, actionId, event) -> {
                    if (actionId == EditorInfo.IME_ACTION_GO
                            || (event != null && event.getKeyCode() == KeyEvent.KEYCODE_ENTER)) {
                        navigateFromBar();
                        return true;
                    }
                    return false;
                });
        LinearLayout.LayoutParams urlLp = new LinearLayout.LayoutParams(0, dp(40), 1f);
        urlLp.setMargins(dp(4), 0, dp(4), 0);
        navBar.addView(urlInput, urlLp);

        Button goButton = new Button(this);
        goButton.setText("前往");
        goButton.setTextSize(13f);
        goButton.setOnClickListener(v -> navigateFromBar());
        navBar.addView(goButton, new LinearLayout.LayoutParams(dp(54), dp(40)));

        Button menuButton = makeNavButton("⋮", "菜单", this::showBrowserMenu);
        menuButton.setTextSize(20f);
        navBar.addView(menuButton);

        rootLayout.addView(
                navBar,
                new LinearLayout.LayoutParams(
                        ViewGroup.LayoutParams.MATCH_PARENT, ViewGroup.LayoutParams.WRAP_CONTENT));

        progressBar =
                new ProgressBar(this, null, android.R.attr.progressBarStyleHorizontal);
        progressBar.setIndeterminate(true);
        progressBar.setMax(100);
        rootLayout.addView(
                progressBar,
                new LinearLayout.LayoutParams(ViewGroup.LayoutParams.MATCH_PARENT, dp(3)));

        FrameLayout contentFrame = new FrameLayout(this);
        browserView = new BrowserView(this);
        browserView.setListener(this);
        contentFrame.addView(
                browserView,
                new FrameLayout.LayoutParams(
                        ViewGroup.LayoutParams.MATCH_PARENT, ViewGroup.LayoutParams.MATCH_PARENT));

        errorPanel = new LinearLayout(this);
        errorPanel.setOrientation(LinearLayout.VERTICAL);
        errorPanel.setPadding(dp(20), dp(20), dp(20), dp(20));
        errorPanel.setBackgroundColor(Color.rgb(254, 242, 242));
        errorText = new TextView(this);
        errorText.setTextColor(Color.rgb(153, 27, 27));
        errorText.setTextSize(14f);
        errorPanel.addView(errorText);
        LinearLayout errButtons = new LinearLayout(this);
        errButtons.setOrientation(LinearLayout.HORIZONTAL);
        Button retryBtn = new Button(this);
        retryBtn.setText("重试");
        retryBtn.setOnClickListener(v -> submitNavigation(currentInputUrl));
        Button errLogBtn = new Button(this);
        errLogBtn.setText("查看诊断日志");
        errLogBtn.setOnClickListener(v -> showLogs());
        Button dismissErrBtn = new Button(this);
        dismissErrBtn.setText("关闭");
        dismissErrBtn.setOnClickListener(v -> errorPanel.setVisibility(View.GONE));
        errButtons.addView(retryBtn);
        errButtons.addView(errLogBtn);
        errButtons.addView(dismissErrBtn);
        errorPanel.addView(errButtons);
        errorPanel.setVisibility(View.GONE);
        contentFrame.addView(
                errorPanel,
                new FrameLayout.LayoutParams(
                        ViewGroup.LayoutParams.MATCH_PARENT, ViewGroup.LayoutParams.WRAP_CONTENT));

        rootLayout.addView(contentFrame, new LinearLayout.LayoutParams(
                ViewGroup.LayoutParams.MATCH_PARENT, 0, 1f));

        statusBar = new TextView(this);
        statusBar.setTextSize(11f);
        statusBar.setSingleLine(true);
        statusBar.setEllipsize(TextUtils.TruncateAt.END);
        statusBar.setPadding(dp(8), dp(3), dp(8), dp(3));
        statusBar.setTextColor(Color.rgb(71, 85, 105));
        statusBar.setBackgroundColor(Color.rgb(248, 250, 252));
        statusBar.setText("引擎初始化中…");
        rootLayout.addView(
                statusBar,
                new LinearLayout.LayoutParams(
                        ViewGroup.LayoutParams.MATCH_PARENT, ViewGroup.LayoutParams.WRAP_CONTENT));

        logPanel = new ScrollView(this);
        logText = new TextView(this);
        logText.setTextSize(11f);
        logText.setTypeface(android.graphics.Typeface.MONOSPACE);
        logText.setTextIsSelectable(true);
        logText.setPadding(dp(10), dp(8), dp(10), dp(8));
        logText.setTextColor(Color.rgb(226, 232, 240));
        logText.setBackgroundColor(Color.rgb(15, 23, 42));
        logPanel.addView(logText);
        logPanel.setVisibility(View.GONE);
        rootLayout.addView(logPanel, new LinearLayout.LayoutParams(
                ViewGroup.LayoutParams.MATCH_PARENT, dp(220)));

        setContentView(rootLayout);
    }

    private Button makeNavButton(String glyph, String desc, View.OnClickListener click) {
        Button btn = new Button(this);
        btn.setText(glyph);
        btn.setContentDescription(desc);
        btn.setTextSize(15f);
        btn.setMinWidth(0);
        btn.setMinimumWidth(0);
        btn.setMinHeight(0);
        btn.setMinimumHeight(0);
        btn.setPadding(0, 0, 0, 0);
        btn.setOnClickListener(click);
        btn.setLayoutParams(new LinearLayout.LayoutParams(dp(38), dp(40)));
        return btn;
    }

    @Override
    public void onViewportSizeChanged(int viewWidthPx, int viewHeightPx) {
        reconfigureViewportAndStart(viewWidthPx, viewHeightPx);
    }

    private void reconfigureViewportAndStart(int viewWidthPx, int viewHeightPx) {
        DisplayMetrics dm = getResources().getDisplayMetrics();
        float density = Math.max(1.0f, dm.density);
        final int cssW;
        final int cssH;
        if (desktopMode) {
            cssW = 1080;
            cssH = Math.max(400, Math.round(viewHeightPx * (1080f / Math.max(1, viewWidthPx))));
        } else {
            cssW = Math.max(320, Math.round(viewWidthPx / density));
            cssH = Math.max(400, Math.round(viewHeightPx / density));
        }
        browserView.setCssViewport(cssW, cssH);

        engineHandler.post(
                () -> {
                    if (destroyed) return;
                    if (tabHandle == 0) {
                        tabHandle =
                                ToyEngine.nativeCreate(
                                        cssW, cssH, currentUserAgent(), acceptLanguageHeader(), jsEnabled);
                        engineWidth = cssW;
                        engineHeight = cssH;
                        ensureBitmap(cssW, cssH);
                        if (HOME_URL.equals(currentInputUrl)) {
                            ToyEngine.nativeLoadHtml(
                                    tabHandle, buildHomeHtml(), HOME_URL);
                        } else {
                            ToyEngine.nativeNavigate(tabHandle, currentInputUrl);
                        }
                        renderOnWorkerLocked(true);
                    } else if (cssW != engineWidth || cssH != engineHeight) {
                        ToyEngine.nativeResize(tabHandle, cssW, cssH);
                        engineWidth = cssW;
                        engineHeight = cssH;
                        ensureBitmap(cssW, cssH);
                        scheduleRender(true);
                    }
                });
    }

    private Bitmap workerBitmap;

    private void ensureBitmap(int w, int h) {
        if (workerBitmap == null || workerBitmap.getWidth() != w || workerBitmap.getHeight() != h) {
            // Never recycle explicitly: a previously posted frame may still be drawing on the UI thread.
            workerBitmap = Bitmap.createBitmap(w, h, Bitmap.Config.ARGB_8888);
        }
    }

    private String currentUserAgent() {
        return desktopMode ? DESKTOP_UA : MOBILE_UA;
    }

    private static String acceptLanguageHeader() {
        Locale locale = Locale.getDefault();
        String tag = locale.toLanguageTag();
        String lang = locale.getLanguage();
        if (!tag.isEmpty() && !lang.isEmpty() && !tag.equalsIgnoreCase(lang)) {
            return tag + "," + lang + ";q=0.9,en;q=0.7";
        }
        return tag.isEmpty() ? "zh-CN,zh;q=0.9,en;q=0.8" : tag + ",en;q=0.8";
    }

    private void navigateFromBar() {
        String raw = urlInput.getText().toString().trim();
        hideKeyboard();
        urlInput.clearFocus();
        if (raw.isEmpty()) {
            submitNavigation(HOME_URL);
            return;
        }
        submitNavigation(normalizeInput(raw));
    }

    static String normalizeInput(String raw) {
        String lower = raw.toLowerCase(Locale.ROOT);
        if (lower.startsWith("http://")
                || lower.startsWith("https://")
                || lower.startsWith("file://")
                || lower.startsWith("about:")
                || lower.startsWith("data:")) {
            return raw;
        }
        if (!raw.contains(" ")
                && (DOMAIN_PATTERN.matcher(raw).matches() || IPV4_PATTERN.matcher(raw).matches())) {
            return "https://" + raw;
        }
        try {
            return "https://www.bing.com/search?q=" + URLEncoder.encode(raw, "UTF-8");
        } catch (UnsupportedEncodingException e) {
            return "https://www.bing.com/search?q=" + raw.replace(' ', '+');
        }
    }

    private void submitNavigation(String url) {
        currentInputUrl = url;
        final long gen = ++generation;
        setLoading(true);
        errorPanel.setVisibility(View.GONE);
        browserView.stopFling();
        engineHandler.post(
                () -> {
                    if (destroyed || tabHandle == 0) return;
                    boolean ok;
                    if (HOME_URL.equals(url)) {
                        ok = ToyEngine.nativeLoadHtml(tabHandle, buildHomeHtml(), HOME_URL);
                    } else {
                        ok = ToyEngine.nativeNavigate(tabHandle, url);
                    }
                    renderOnWorkerLocked(true);
                    String[] state = ToyEngine.nativeGetState(tabHandle);
                    String logs = ok ? null : ToyEngine.nativeGetLogs(tabHandle);
                    mainHandler.post(() -> onNavigationFinished(gen, url, ok, state, logs));
                });
    }

    private void onNavigationFinished(
            long gen, String requested, boolean ok, String[] state, String errorLogs) {
        if (destroyed || gen != generation) return;
        setLoading(false);
        applyState(state);
        if (!HOME_URL.equals(requested)) {
            urlInput.setText(state != null && !TextUtils.isEmpty(state[0]) ? state[0] : requested);
        } else {
            urlInput.setText("");
        }
        if (!ok) {
            String detail = extractLastError(errorLogs);
            errorText.setText("无法访问 " + requested + "\n\n" + detail);
            errorPanel.setVisibility(View.VISIBLE);
        } else {
            errorPanel.setVisibility(View.GONE);
        }
        if (logPanel.getVisibility() == View.VISIBLE) refreshLogs();
    }

    private static String extractLastError(String logs) {
        if (TextUtils.isEmpty(logs)) return "未知网络错误（请检查网络连接或查看诊断日志）";
        String[] lines = logs.split("\n");
        for (int i = lines.length - 1; i >= 0; --i) {
            if (lines[i].contains("[error]") || lines[i].contains("navigation failed")) {
                return lines[i];
            }
        }
        return lines[lines.length - 1];
    }

    private void goBack() {
        runHistoryAction(0);
    }

    private void goForward() {
        runHistoryAction(1);
    }

    private void reload() {
        if (HOME_URL.equals(currentInputUrl)) {
            submitNavigation(HOME_URL);
            return;
        }
        runHistoryAction(2);
    }

    private void runHistoryAction(int kind) {
        final long gen = ++generation;
        setLoading(true);
        browserView.stopFling();
        engineHandler.post(
                () -> {
                    if (destroyed || tabHandle == 0) return;
                    boolean ok;
                    if (kind == 0) ok = ToyEngine.nativeBack(tabHandle);
                    else if (kind == 1) ok = ToyEngine.nativeForward(tabHandle);
                    else ok = ToyEngine.nativeReload(tabHandle);
                    renderOnWorkerLocked(true);
                    String[] state = ToyEngine.nativeGetState(tabHandle);
                    mainHandler.post(
                            () -> {
                                if (destroyed || gen != generation) return;
                                setLoading(false);
                                errorPanel.setVisibility(View.GONE);
                                applyState(state);
                                if (state != null) {
                                    currentInputUrl =
                                            HOME_URL.equals(state[0]) || TextUtils.isEmpty(state[0])
                                                    ? currentInputUrl
                                                    : state[0];
                                    if ("https://toy.home/".equals(state[0])) {
                                        currentInputUrl = HOME_URL;
                                        urlInput.setText("");
                                    } else if (!TextUtils.isEmpty(state[0])) {
                                        urlInput.setText(state[0]);
                                    }
                                }
                            });
                });
    }

    @Override
    public void onScrollRequested(double cssScrollY) {
        pendingScrollY = cssScrollY;
        scheduleRender(false);
    }

    @Override
    public void onTapRequested(float cssX, float cssY) {
        final long gen = generation;
        setLoading(true);
        engineHandler.post(
                () -> {
                    if (destroyed || tabHandle == 0) return;
                    String beforeUrl = ToyEngine.nativeGetState(tabHandle)[0];
                    ToyEngine.nativeClick(tabHandle, cssX, cssY);
                    renderOnWorkerLocked(true);
                    String[] state = ToyEngine.nativeGetState(tabHandle);
                    boolean navigated = !TextUtils.equals(beforeUrl, state[0]);
                    mainHandler.post(
                            () -> {
                                if (destroyed || gen != generation) return;
                                setLoading(false);
                                applyState(state);
                                if (navigated) {
                                    if ("https://toy.home/".equals(state[0])) {
                                        currentInputUrl = HOME_URL;
                                        urlInput.setText("");
                                    } else {
                                        currentInputUrl = state[0];
                                        urlInput.setText(state[0]);
                                    }
                                }
                                if (logPanel.getVisibility() == View.VISIBLE) refreshLogs();
                            });
                });
    }

    @Override
    public void onLinkLongPressed(float cssX, float cssY) {
        engineHandler.post(
                () -> {
                    if (destroyed || tabHandle == 0) return;
                    String link = ToyEngine.nativeLinkAt(tabHandle, cssX, cssY);
                    if (TextUtils.isEmpty(link)) return;
                    mainHandler.post(
                            () -> {
                                if (destroyed) return;
                                new AlertDialog.Builder(this)
                                        .setTitle("打开链接？")
                                        .setMessage(link)
                                        .setPositiveButton("打开", (d, w) -> submitNavigation(link))
                                        .setNegativeButton("取消", null)
                                        .show();
                            });
                });
    }

    private void scheduleRender(boolean immediate) {
        if (immediate) {
            pendingScrollY = -2.0; // force render even if scroll position did not change
        }
        if (renderScheduled.compareAndSet(false, true)) {
            engineHandler.post(this::drainRenderOnWorker);
        }
    }

    private void drainRenderOnWorker() {
        if (destroyed || tabHandle == 0) {
            renderScheduled.set(false);
            return;
        }
        if (pendingScrollY >= 0.0) {
            ToyEngine.nativeScrollTo(tabHandle, pendingScrollY);
            pendingScrollY = -1.0;
        }
        renderOnWorkerLocked(false);
    }

    /** Must run on engineHandler; leaves renderScheduled false on exit (UI thread reads result). */
    private void renderOnWorkerLocked(boolean synchronous) {
        if (tabHandle == 0 || workerBitmap == null) {
            renderScheduled.set(false);
            return;
        }
        int rc = ToyEngine.nativeRender(tabHandle, workerBitmap);
        if (rc == 1) {
            ensureBitmap(
                    ToyEngine.nativeGetFrameWidth(tabHandle),
                    ToyEngine.nativeGetFrameHeight(tabHandle));
            rc = ToyEngine.nativeRender(tabHandle, workerBitmap);
        }
        final int finalRc = rc;
        final String[] state = ToyEngine.nativeGetState(tabHandle);
        final Bitmap ready = workerBitmap;
        final boolean more = pendingScrollY != -1.0;
        if (!more) renderScheduled.set(false);
        mainHandler.post(
                () -> {
                    if (destroyed) return;
                    if (finalRc == 0) {
                        browserView.setFrame(ready);
                        browserView.invalidate();
                    }
                    applyState(state);
                    if (more) scheduleRender(false);
                });
    }

    private void applyState(String[] state) {
        if (state == null || state.length < 7) return;
        setButtonEnabled(backButton, "1".equals(state[2]));
        setButtonEnabled(forwardButton, "1".equals(state[3]));
        try {
            double sy = Double.parseDouble(state[4]);
            currentMaxScroll = Double.parseDouble(state[5]);
            browserView.setScrollState(sy, currentMaxScroll);
        } catch (NumberFormatException ignored) {
            // Keep prior scroll state.
        }
        ActionBar bar = getActionBar();
        if (bar != null) {
            bar.setSubtitle(TextUtils.isEmpty(state[1]) ? "Toy Browser" : state[1]);
            statusBar.setText(state[6]);
        } else {
            statusBar.setText(
                    TextUtils.isEmpty(state[1]) ? state[6] : state[1] + "  ·  " + state[6]);
        }
    }

    private static void setButtonEnabled(Button button, boolean enabled) {
        button.setEnabled(enabled);
        button.setAlpha(enabled ? 1.0f : 0.35f);
    }

    private void setLoading(boolean value) {
        loading = value;
        progressBar.setVisibility(value ? View.VISIBLE : View.INVISIBLE);
        reloadButton.setContentDescription(value ? "加载中" : "刷新");
        reloadButton.setText(value ? "✕" : "⟳");
    }

    private void populateMenu(Menu menu) {
        menu.clear();
        menu.add(0, MENU_HOME, 0, "引擎主页");
        menu.add(0, MENU_MODE, 1, desktopMode ? "切换：移动模式" : "切换：桌面模式 (1080px)");
        menu.add(0, MENU_JS, 2, jsEnabled ? "JavaScript：已开启" : "JavaScript：已关闭");
        menu.add(0, MENU_LOGS, 3, "加载 / TLS 诊断日志");
        menu.add(0, MENU_SAVE_PNG, 4, "保存整页 PNG");
        menu.add(0, MENU_ABOUT, 5, "引擎与证书信息");
    }

    /** Always reachable even under a NoActionBar theme on devices without a hardware menu key. */
    private void showBrowserMenu(View anchor) {
        PopupMenu popup = new PopupMenu(this, anchor);
        populateMenu(popup.getMenu());
        popup.setOnMenuItemClickListener(this::onOptionsItemSelected);
        popup.show();
    }

    @Override
    public boolean onCreateOptionsMenu(Menu menu) {
        populateMenu(menu);
        return true;
    }

    @Override
    public boolean onOptionsItemSelected(MenuItem item) {
        switch (item.getItemId()) {
            case MENU_HOME:
                urlInput.setText("");
                submitNavigation(HOME_URL);
                return true;
            case MENU_MODE:
                desktopMode = !desktopMode;
                recreateEngineForOptions();
                return true;
            case MENU_JS:
                jsEnabled = !jsEnabled;
                recreateEngineForOptions();
                return true;
            case MENU_LOGS:
                if (logPanel.getVisibility() == View.VISIBLE) {
                    logPanel.setVisibility(View.GONE);
                } else {
                    showLogs();
                }
                return true;
            case MENU_SAVE_PNG:
                saveFullPagePng();
                return true;
            case MENU_ABOUT:
                showAboutDialog();
                return true;
            default:
                return super.onOptionsItemSelected(item);
        }
    }

    private void recreateEngineForOptions() {
        invalidateOptionsMenu();
        final String targetUrl = currentInputUrl;
        final long gen = ++generation;
        final int w = browserView.getWidth() > 0 ? browserView.getWidth() : dp(390);
        final int h = browserView.getHeight() > 0 ? browserView.getHeight() : dp(800);
        DisplayMetrics dm = getResources().getDisplayMetrics();
        final float density = Math.max(1.0f, dm.density);
        final int cssW = desktopMode ? 1080 : Math.max(320, Math.round(w / density));
        final int cssH =
                desktopMode
                        ? Math.max(400, Math.round(h * (1080f / Math.max(1, w))))
                        : Math.max(400, Math.round(h / density));
        browserView.setCssViewport(cssW, cssH);
        setLoading(true);
        engineHandler.post(
                () -> {
                    if (destroyed) return;
                    if (tabHandle != 0) {
                        ToyEngine.nativeDestroy(tabHandle);
                        tabHandle = 0;
                    }
                    engineWidth = cssW;
                    engineHeight = cssH;
                    tabHandle =
                            ToyEngine.nativeCreate(
                                    cssW, cssH, currentUserAgent(), acceptLanguageHeader(), jsEnabled);
                    ensureBitmap(cssW, cssH);
                    boolean ok;
                    if (HOME_URL.equals(targetUrl)) {
                        ok = ToyEngine.nativeLoadHtml(tabHandle, buildHomeHtml(), HOME_URL);
                    } else {
                        ok = ToyEngine.nativeNavigate(tabHandle, targetUrl);
                    }
                    renderOnWorkerLocked(true);
                    String[] state = ToyEngine.nativeGetState(tabHandle);
                    String logs = ok ? null : ToyEngine.nativeGetLogs(tabHandle);
                    mainHandler.post(() -> onNavigationFinished(gen, targetUrl, ok, state, logs));
                });
    }

    private void showLogs() {
        logPanel.setVisibility(View.VISIBLE);
        refreshLogs();
    }

    private void refreshLogs() {
        engineHandler.post(
                () -> {
                    String logs = tabHandle == 0 ? "engine not ready" : ToyEngine.nativeGetLogs(tabHandle);
                    mainHandler.post(
                            () -> {
                                if (destroyed) return;
                                logText.setText(TextUtils.isEmpty(logs) ? "(暂无日志)" : logs);
                            });
                });
    }

    private void saveFullPagePng() {
        File dir = getExternalFilesDir(Environment.DIRECTORY_PICTURES);
        if (dir == null) dir = getFilesDir();
        String stamp = new SimpleDateFormat("yyyyMMdd-HHmmss", Locale.US).format(new Date());
        File out = new File(dir, "toybrowser-" + stamp + ".png");
        Toast.makeText(this, "正在导出整页 PNG…", Toast.LENGTH_SHORT).show();
        engineHandler.post(
                () -> {
                    String err =
                            tabHandle == 0
                                    ? "engine not ready"
                                    : ToyEngine.nativeSavePng(tabHandle, out.getAbsolutePath(), true);
                    mainHandler.post(
                            () -> {
                                if (destroyed) return;
                                if (TextUtils.isEmpty(err)) {
                                    new AlertDialog.Builder(this)
                                            .setTitle("PNG 已保存")
                                            .setMessage(out.getAbsolutePath())
                                            .setPositiveButton("好", null)
                                            .show();
                                } else {
                                    Toast.makeText(this, "保存失败: " + err, Toast.LENGTH_LONG).show();
                                }
                            });
                });
    }

    private void showAboutDialog() {
        engineHandler.post(
                () -> {
                    int fonts = ToyEngine.nativeFontCount();
                    String tls = ToyEngine.nativeTlsBackend();
                    String[] state = tabHandle == 0 ? null : ToyEngine.nativeGetState(tabHandle);
                    mainHandler.post(
                            () -> {
                                if (destroyed) return;
                                String msg =
                                        "渲染内核：零依赖 C++20 Toy Browser（HTML/CSS → Style → Layout → DisplayList → 软件光栅化）\n\n"
                                                + "TLS 后端："
                                                + tls
                                                + "\n证书链与 HTTPS 主机名/SAN 校验：强制开启（无跳过开关）\n"
                                                + "已加载系统字体："
                                                + fonts
                                                + " 个字族（含 /system/fonts 与 Noto CJK .ttc）\n"
                                                + "JavaScript："
                                                + (jsEnabled ? "开启" : "关闭")
                                                + "\n视口模式："
                                                + (desktopMode ? "桌面 1080 CSS px" : "移动自适应 dp")
                                                + "\n\n当前帧遥测：\n"
                                                + (state != null ? state[6] : "N/A");
                                new AlertDialog.Builder(this)
                                        .setTitle("引擎信息")
                                        .setMessage(msg)
                                        .setPositiveButton("好", null)
                                        .show();
                            });
                });
    }

    private String buildHomeHtml() {
        int fonts = tabHandle == 0 ? 0 : ToyEngine.nativeFontCount();
        String mode = desktopMode ? "桌面 (1080px)" : "移动 (" + engineWidth + "px)";
        return "<!doctype html><html lang=\"zh-CN\"><head><meta charset=\"utf-8\">"
                + "<title>Toy Browser · 公网实测主页</title><style>"
                + "body { font-family: Roboto, 'Noto Sans CJK SC', sans-serif; margin: 0; padding: 18px; background: #f8fafc; color: #0f172a; }"
                + "h1 { font-size: 24px; color: #1d4ed8; margin: 4px 0 8px; }"
                + "h2 { font-size: 17px; margin: 18px 0 8px; color: #334155; }"
                + "p, li { font-size: 14px; line-height: 1.55; }"
                + ".card { background: #ffffff; border: 1px solid #cbd5e1; padding: 12px; margin-bottom: 12px; }"
                + "a { color: #1d4ed8; text-decoration: underline; font-weight: bold; }"
                + "li { margin-bottom: 8px; }"
                + "button { background: #2563eb; color: #ffffff; padding: 8px 14px; border: 1px solid #1e40af; font-size: 14px; }"
                + ".ok { color: #047857; font-weight: bold; }"
                + "code { font-family: monospace; background: #e2e8f0; padding: 1px 4px; }"
                + "</style></head><body>"
                + "<h1>Toy Browser 公网实测</h1>"
                + "<div class=\"card\"><p>当前由 <b>零依赖 C++20 手写引擎</b>直接渲染（非系统 WebView）。</p>"
                + "<p>系统字体：<span class=\"ok\">" + fonts + " 个字族</span> ｜ 视口：" + mode
                + " ｜ HTTPS：系统 Conscrypt 强制证书 + SAN 校验</p></div>"
                + "<h2>1. 真实公网 HTTPS 站点</h2><div class=\"card\"><ul>"
                + "<li><a href=\"https://www.wikipedia.org/\">Wikipedia 多语言门户</a>（重定向 / gzip / 外链 CSS）</li>"
                + "<li><a href=\"https://zh.wikipedia.org/wiki/浏览器引擎\">中文维基百科 · 浏览器引擎</a>（中文 CJK 字体回退 + 响应式布局）</li>"
                + "<li><a href=\"https://www.bing.com/\">Bing 搜索</a>（可在地址栏直接输入关键词搜索）</li>"
                + "<li><a href=\"https://github.com/\">GitHub 首页</a>（大型真实 DOM / 多外链样式表）</li>"
                + "<li><a href=\"https://developer.mozilla.org/zh-CN/\">MDN Web Docs</a>（技术文档排版）</li>"
                + "<li><a href=\"https://example.com/\">example.com</a>（IANA 标准 HTTPS 测试页）</li>"
                + "<li><a href=\"https://httpbin.org/html\">httpbin.org/html</a>（HTTP 测试服务）</li>"
                + "<li><a href=\"http://neverssl.com/\">neverssl.com</a>（明文 HTTP → 公网连通性对照）</li>"
                + "</ul></div>"
                + "<h2>2. 本机 JS / DOM / 增量脏矩形测试</h2><div class=\"card\">"
                + "<p>点击次数：<b id=\"count\">0</b> ｜ <span id=\"price\" style=\"color:#b91c1c\">价格文本颜色</span></p>"
                + "<p><button id=\"inc\">点我 +1（触发 JS → LCA 增量样式 → 脏矩形重绘）</button></p>"
                + "</div>"
                + "<h2>3. 网络与调试提示</h2><div class=\"card\"><ul>"
                + "<li>地址栏输入 <code>wikipedia.org</code> 会自动补全为 <code>https://wikipedia.org</code>；输入带空格的词组会跳转 Bing 搜索。</li>"
                + "<li>点击正文链接即可公网跳转；<b>长按链接</b>可先查看目标 URL；右上角菜单可查看每一跳的 <b>TLS 版本 / 加密套件 / 证书 CN / SAN</b> 审计日志。</li>"
                + "<li>若某站点无法打开，菜单 → <b>加载 / TLS 诊断日志</b> 会显示 DNS、超时或证书错误（自签名/过期证书会被明确拒绝，不会静默放行）。</li>"
                + "<li>部分现代网站依赖 Flexbox / Grid / ECMAScript 新特性，本引擎实现的是 CSS 2.2 常规流 + inline-block + ES2020 子集，排版会与 Chromium 有差异。</li>"
                + "</ul></div>"
                + "<script>(function(){var n=0;var b=document.getElementById('inc');var c=document.getElementById('count');var p=document.getElementById('price');"
                + "b.addEventListener('click',function(){n=n+1;c.textContent=String(n);p.style.color=(n%2===0?'#b91c1c':'#047857');console.log('click count='+n);});})();</script>"
                + "</body></html>";
    }

    // getSystemWindowInset* and SOFT_INPUT_ADJUST_RESIZE are the required paths on API 26..29;
    // API 30+ uses WindowInsets.Type above (windowSoftInputMode="adjustResize" is set in manifest).
    @SuppressWarnings("deprecation")
    private void applySystemBarInsets() {
        rootLayout.setOnApplyWindowInsetsListener(
                (v, insets) -> {
                    int top;
                    int bottom;
                    if (Build.VERSION.SDK_INT >= 30) {
                        android.graphics.Insets bars =
                                insets.getInsets(
                                        WindowInsets.Type.systemBars()
                                                | WindowInsets.Type.displayCutout());
                        top = bars.top;
                        bottom = bars.bottom;
                    } else {
                        top = insets.getSystemWindowInsetTop();
                        bottom = insets.getSystemWindowInsetBottom();
                    }
                    v.setPadding(0, top, 0, bottom);
                    return insets;
                });
        getWindow().setSoftInputMode(WindowManager.LayoutParams.SOFT_INPUT_ADJUST_RESIZE);
    }

    @SuppressLint("WrongConstant")
    private void installBackHandling() {
        if (Build.VERSION.SDK_INT >= 33) {
            backCallback =
                    () -> {
                        if (!handleBackInternal()) finish();
                    };
            getOnBackInvokedDispatcher()
                    .registerOnBackInvokedCallback(
                            OnBackInvokedDispatcher.PRIORITY_DEFAULT, backCallback);
        }
    }

    private boolean handleBackInternal() {
        if (logPanel.getVisibility() == View.VISIBLE) {
            logPanel.setVisibility(View.GONE);
            return true;
        }
        if (errorPanel.getVisibility() == View.VISIBLE) {
            errorPanel.setVisibility(View.GONE);
            return true;
        }
        if (backButton.isEnabled()) {
            goBack();
            return true;
        }
        return false;
    }

    @Override
    @SuppressWarnings("deprecation")
    public void onBackPressed() {
        if (Build.VERSION.SDK_INT < 33) {
            if (!handleBackInternal()) super.onBackPressed();
        } else {
            super.onBackPressed();
        }
    }

    private void hideKeyboard() {
        View focused = getCurrentFocus();
        if (focused != null) {
            InputMethodManager imm =
                    (InputMethodManager) getSystemService(INPUT_METHOD_SERVICE);
            if (imm != null) imm.hideSoftInputFromWindow(focused.getWindowToken(), 0);
        }
    }

    @Override
    protected void onSaveInstanceState(Bundle outState) {
        super.onSaveInstanceState(outState);
        outState.putString("url", currentInputUrl);
    }

    @Override
    protected void onDestroy() {
        destroyed = true;
        generation++;
        if (backCallback != null && Build.VERSION.SDK_INT >= 33) {
            getOnBackInvokedDispatcher().unregisterOnBackInvokedCallback(backCallback);
            backCallback = null;
        }
        if (engineHandler != null) {
            engineHandler.post(
                    () -> {
                        if (tabHandle != 0) {
                            ToyEngine.nativeDestroy(tabHandle);
                            tabHandle = 0;
                        }
                        if (engineThread != null) engineThread.quitSafely();
                    });
        }
        super.onDestroy();
    }

    private int dp(int v) {
        return Math.round(v * getResources().getDisplayMetrics().density);
    }
}
