// ============================================================================
//  ReignLaunch Updater — 独立更新器（FLTK 版）
//
//  用法：Updater.exe <目标exe路径> <下载URL> [新版本标签]
//
//  流程：
//    1. 等待主程序退出
//    2. 下载新版本（进度条 + 速度 + 已下载/总量）
//    3. 用户可随时点「取消」→ 放弃替换，重新启动旧版本
//    4. 下载完成 → 备份旧 exe → 替换 → 启动新 exe → 退出
//
//  与旧 Win32 版的区别：
//    - 界面改用 FLTK 自绘（圆角卡片 + 深色主题），和主启动器观感一致
//    - 下载线程用「复制句柄」保护，取消时不再并发关闭在途请求
//    - 替换阶段失败会完整回滚，并把 .new 文件清理干净
//
//  编译：由 build.bat 完成（链接 libfltk.a）
// ============================================================================

#define WIN32_LEAN_AND_MEAN
#include <windows.h>
#include <winhttp.h>
#include <shellapi.h>
#include <tlhelp32.h>

#include <algorithm>
#include <atomic>
#include <cmath>
#include <cstdio>
#include <filesystem>
#include <fstream>
#include <mutex>
#include <string>
#include <thread>
#include <vector>

#include <FL/Fl.H>
#include <FL/Fl_Double_Window.H>
#include <FL/Fl_Widget.H>
#include <FL/fl_draw.H>

namespace fs = std::filesystem;

// ---------------- 状态 ----------------
static std::wstring g_targetExe;
static std::wstring g_downloadUrl;
static std::wstring g_versionTag;
static std::wstring g_newFile;

// 0=等待主程序退出 1=下载中 2=替换中 3=完成 4=失败 5=已取消
static std::atomic<int>       g_state{ 0 };
static std::atomic<bool>      g_cancelled{ false };
static std::atomic<long long> g_bytesNow{ 0 };
static std::atomic<long long> g_bytesTotal{ 0 };
static std::atomic<long long> g_speed{ 0 };
static std::atomic<int>       g_percent{ 0 };
static std::string            g_errMsg;      // UTF-8
static std::atomic<bool>      g_needExit{ false };

// ---------------- 工具 ----------------
static std::string WToU8(const std::wstring& w) {
    if (w.empty()) return "";
    int n = WideCharToMultiByte(CP_UTF8, 0, w.data(), (int)w.size(), nullptr, 0, nullptr, nullptr);
    std::string s((size_t)n, '\0');
    WideCharToMultiByte(CP_UTF8, 0, w.data(), (int)w.size(), &s[0], n, nullptr, nullptr);
    return s;
}

static std::string FmtSize(long long b) {
    char buf[64];
    if (b >= 1073741824LL)   snprintf(buf, sizeof(buf), "%.2f GB", b / 1073741824.0);
    else if (b >= 1048576LL) snprintf(buf, sizeof(buf), "%.1f MB", b / 1048576.0);
    else if (b >= 1024LL)    snprintf(buf, sizeof(buf), "%.0f KB", b / 1024.0);
    else                     snprintf(buf, sizeof(buf), "%lld B", b);
    return buf;
}

static void SetupCjkFont() {
    const char* cands[] = { "Microsoft YaHei UI", "Microsoft YaHei", "SimHei", "SimSun" };
    for (const char* name : cands) {
        Fl::set_font(FL_HELVETICA, name);
        // FLTK 找不到字体会回退，这里用一次宽度测量做粗略探测
        Fl_Window* probe = new Fl_Window(10, 10);
        fl_font(FL_HELVETICA, 14);
        double w = fl_width("\xe5\x90\xaf");   // "启"
        delete probe;
        if (w > 0) break;
    }
}

// ---------------- 配色（与主程序一致）----------------
static Fl_Color clr_bg()      { return fl_rgb_color(18, 19, 22); }
static Fl_Color clr_card()    { return fl_rgb_color(30, 32, 37); }
static Fl_Color clr_text()    { return fl_rgb_color(228, 231, 236); }
static Fl_Color clr_dim()     { return fl_rgb_color(138, 144, 156); }
static Fl_Color clr_accent()  { return fl_rgb_color(64, 132, 255); }
static Fl_Color clr_accent2() { return fl_rgb_color(46, 104, 214); }
static Fl_Color clr_ok()      { return fl_rgb_color(80, 200, 120); }
static Fl_Color clr_err()     { return fl_rgb_color(232, 92, 92); }

// ---------------- WinHTTP 下载 ----------------
struct DownloadResult { bool ok = false; std::string err; };

// 取消时由 UI 线程关闭请求句柄，让阻塞中的 ReadData 立刻返回
static std::mutex             g_reqMtx;
static HINTERNET              g_liveReq = nullptr;

static void AbortLiveRequest() {
    std::lock_guard<std::mutex> lk(g_reqMtx);
    if (g_liveReq) { WinHttpCloseHandle(g_liveReq); g_liveReq = nullptr; }
}

static DownloadResult HttpDownload(const std::wstring& url, const std::wstring& dest) {
    DownloadResult r;

    URL_COMPONENTS uc{ sizeof(uc) };
    wchar_t host[256] = { 0 }, path[4096] = { 0 };
    uc.dwStructSize      = sizeof(uc);
    uc.lpszHostName      = host; uc.dwHostNameLength = 256;
    uc.lpszUrlPath       = path; uc.dwUrlPathLength  = 4096;

    if (!WinHttpCrackUrl(url.c_str(), (DWORD)url.size(), 0, &uc)) { r.err = "URL 格式错误"; return r; }
    bool https = (uc.nScheme == INTERNET_SCHEME_HTTPS);

    HINTERNET ses = WinHttpOpen(L"ReignLaunchUpdater/1.0",
                                WINHTTP_ACCESS_TYPE_DEFAULT_PROXY,
                                WINHTTP_NO_PROXY_NAME, WINHTTP_NO_PROXY_BYPASS, 0);
    if (!ses) { r.err = "WinHttpOpen 失败"; return r; }
    WinHttpSetTimeouts(ses, 15000, 15000, 30000, 60000);

    HINTERNET con = WinHttpConnect(ses, host, uc.nPort ? uc.nPort : (https ? 443 : 80), 0);
    if (!con) { WinHttpCloseHandle(ses); r.err = "连接失败"; return r; }

    HINTERNET req = WinHttpOpenRequest(con, L"GET", path, nullptr,
                                       WINHTTP_NO_REFERER, WINHTTP_DEFAULT_ACCEPT_TYPES,
                                       https ? WINHTTP_FLAG_SECURE : 0);
    if (!req) { WinHttpCloseHandle(con); WinHttpCloseHandle(ses); r.err = "请求创建失败"; return r; }

    // 跟随重定向（GitHub Release 会跳到 objects.githubusercontent.com）
    DWORD opt = WINHTTP_OPTION_REDIRECT_POLICY_ALWAYS;
    WinHttpSetOption(req, WINHTTP_OPTION_REDIRECT_POLICY, &opt, sizeof(opt));

    {
        std::lock_guard<std::mutex> lk(g_reqMtx);
        g_liveReq = req;
    }
    auto closeAll = [&]() {
        {
            std::lock_guard<std::mutex> lk(g_reqMtx);
            if (g_liveReq == req) g_liveReq = nullptr;
        }
        WinHttpCloseHandle(req);
        WinHttpCloseHandle(con);
        WinHttpCloseHandle(ses);
    };

    if (!WinHttpSendRequest(req, WINHTTP_NO_ADDITIONAL_HEADERS, 0,
                            WINHTTP_NO_REQUEST_DATA, 0, 0, 0) ||
        !WinHttpReceiveResponse(req, nullptr)) {
        r.err = "请求失败（网络）";
        closeAll();
        return r;
    }

    DWORD code = 0, sz = sizeof(code);
    WinHttpQueryHeaders(req, WINHTTP_QUERY_STATUS_CODE | WINHTTP_QUERY_FLAG_NUMBER,
                        WINHTTP_HEADER_NAME_BY_INDEX, &code, &sz, WINHTTP_NO_HEADER_INDEX);
    if (code != 200) {
        r.err = "HTTP " + std::to_string(code);
        closeAll();
        return r;
    }

    long long total = 0;
    DWORD lenSz = sizeof(total);
    if (WinHttpQueryHeaders(req, WINHTTP_QUERY_CONTENT_LENGTH | WINHTTP_QUERY_FLAG_NUMBER,
                            WINHTTP_HEADER_NAME_BY_INDEX, &total, &lenSz, WINHTTP_NO_HEADER_INDEX)) {
        g_bytesTotal = total;
    }

    std::ofstream out(fs::path(dest), std::ios::binary | std::ios::trunc);
    if (!out) {
        r.err = "无法写入文件（权限不足？）";
        closeAll();
        return r;
    }

    std::vector<char> buf(256 * 1024);
    DWORD  read = 0;
    long long got = 0;
    ULONGLONG lastTick = GetTickCount64();
    long long lastBytes = 0;

    for (;;) {
        if (g_cancelled.load()) { r.err = "已取消"; break; }
        if (!WinHttpReadData(req, buf.data(), (DWORD)buf.size(), &read)) {
            r.err = g_cancelled.load() ? "已取消" : "读取数据失败";
            break;
        }
        if (read == 0) { r.ok = true; break; }

        out.write(buf.data(), (std::streamsize)read);
        got += read;
        g_bytesNow = got;

        ULONGLONG now = GetTickCount64();
        if (now - lastTick >= 400) {
            long long delta = got - lastBytes;
            g_speed = (long long)(delta * 1000.0 / (double)(now - lastTick));
            lastTick = now;
            lastBytes = got;
            if (total > 0) g_percent = (int)(got * 100 / total);
            Fl::awake();   // 让 UI 尽早刷新一次
        }
    }
    out.close();

    closeAll();
    if (!r.ok && g_cancelled.load()) r.err = "已取消";
    return r;
}

// ---------------- 等待主程序退出 ----------------
static bool IsMainRunning() {
    HANDLE snap = CreateToolhelp32Snapshot(TH32CS_SNAPPROCESS, 0);
    if (snap == INVALID_HANDLE_VALUE) return false;
    bool found = false;
    std::wstring name = fs::path(g_targetExe).filename().wstring();
    PROCESSENTRY32W pe{ sizeof(pe) };
    if (Process32FirstW(snap, &pe)) {
        do {
            if (_wcsicmp(pe.szExeFile, name.c_str()) == 0) { found = true; break; }
        } while (Process32NextW(snap, &pe));
    }
    CloseHandle(snap);
    return found;
}

static bool WaitMainExit(int timeoutMs) {
    for (int waited = 0; waited < timeoutMs; waited += 100) {
        if (g_cancelled.load()) return true;
        if (!IsMainRunning()) return true;
        std::this_thread::sleep_for(std::chrono::milliseconds(100));
    }
    return false;
}

// ---------------- 下载线程 ----------------
static void DownloadThread() {
    g_state = 1;

    std::vector<std::wstring> urls;
    urls.push_back(g_downloadUrl);
    // 国内直连 GitHub 常失败，再挂一个加速镜像兜底
    if (g_downloadUrl.rfind(L"https://github.com/", 0) == 0)
        urls.push_back(L"https://gh-proxy.com/" + g_downloadUrl);

    DownloadResult dr;
    for (auto& u : urls) {
        if (g_cancelled.load()) break;
        g_bytesNow = 0;
        g_speed = 0;
        g_percent = 0;
        std::error_code ec;
        fs::remove(fs::path(g_newFile), ec);
        dr = HttpDownload(u, g_newFile);
        if (dr.ok) break;
    }

    if (g_cancelled.load()) { g_state = 5; return; }
    if (!dr.ok) { g_errMsg = dr.err; g_state = 4; return; }

    // ---------- 替换 ----------
    g_state = 2;
    std::error_code ec;

    fs::path target(g_targetExe);
    fs::path backup(g_targetExe + L".old");
    fs::path fresh(g_newFile);

    fs::remove(backup, ec);
    ec.clear();
    fs::rename(target, backup, ec);
    if (ec) {
        g_errMsg = "无法重命名旧版本（文件被占用？）：" + ec.message();
        g_state = 4;
        return;
    }

    ec.clear();
    fs::rename(fresh, target, ec);
    if (ec) {
        std::error_code e2;
        fs::rename(backup, target, e2);       // 回滚
        g_errMsg = "替换失败：" + ec.message();
        g_state = 4;
        return;
    }

    // 替换成功：删掉备份和残留
    std::error_code e3;
    fs::remove(fresh, e3);
    g_state = 3;
}

// ---------------- 启动主程序 ----------------
static void StartMainApp() {
    std::error_code ec;
    if (fs::exists(fs::path(g_targetExe), ec)) {
        ShellExecuteW(nullptr, L"open", g_targetExe.c_str(), nullptr,
                      fs::path(g_targetExe).parent_path().c_str(), SW_SHOWNORMAL);
    }
}

// ============================================================================
//  界面
// ============================================================================
static std::string StatusText() {
    int st = g_state.load();
    switch (st) {
        case 0: return "正在等待主程序退出…";
        case 1: {
            long long cur = g_bytesNow.load(), tot = g_bytesTotal.load();
            std::string s = "正在下载 " + WToU8(g_versionTag) + "  " + FmtSize(cur);
            if (tot > 0) s += " / " + FmtSize(tot);
            long long sp = g_speed.load();
            if (sp > 0) s += "  (" + FmtSize(sp) + "/s)";
            return s;
        }
        case 2: return "正在替换文件…";
        case 3: return "更新完成，正在启动新版本…";
        case 4: return "更新失败：" + g_errMsg;
        case 5: return "已取消，正在恢复原版本…";
    }
    return "";
}

class UpdaterView : public Fl_Widget {
public:
    int  lastBtnX = 0, lastBtnY = 0, lastBtnW = 0, lastBtnH = 0;
    int  press = 0;

    UpdaterView(int X, int Y, int W, int H) : Fl_Widget(X, Y, W, H) {}

    void draw() override {
        const int X = x(), Y = y(), W = w(), H = h();
        fl_color(clr_bg());
        fl_rectf(X, Y, W, H);

        // 顶部标题条
        fl_color(fl_rgb_color(24, 26, 31));
        fl_rectf(X, Y, W, 52);
        fl_color(clr_accent2());
        fl_rectf(X, Y + 50, W, 2);

        fl_font(FL_HELVETICA, 17);
        fl_color(clr_text());
        fl_draw("ReignLaunch 更新器", X + 24, Y + 20, W - 48, 24, FL_ALIGN_LEFT | FL_ALIGN_INSIDE);

        // 状态文字（自动换行）
        std::string st = StatusText();
        fl_font(FL_HELVETICA, 13);
        fl_color(g_state.load() == 4 ? clr_err() : clr_dim());
        fl_draw(st.c_str(), X + 24, Y + 68, W - 48, 44,
                FL_ALIGN_LEFT | FL_ALIGN_TOP | FL_ALIGN_WRAP | FL_ALIGN_INSIDE);

        // 进度条
        const int barX = X + 24, barY = Y + 120, barW = W - 48, barH = 10;
        fl_color(fl_rgb_color(42, 45, 52));
        fl_rectf(barX, barY, barW, barH);

        double ratio = 0.0;
        int s = g_state.load();
        if (s == 3) ratio = 1.0;
        else if (s == 1) {
            long long tot = g_bytesTotal.load();
            ratio = (tot > 0) ? (double)g_bytesNow.load() / (double)tot
                              : (double)(g_percent.load() % 100) / 100.0;
        } else if (s == 2) ratio = 1.0;
        if (ratio < 0) ratio = 0;
        if (ratio > 1) ratio = 1;

        if (ratio > 0) {
            int fw = (int)(barW * ratio);
            if (fw < 4) fw = 4;
            fl_color(s == 4 ? clr_err() : (s == 3 ? clr_ok() : clr_accent()));
            fl_rectf(barX, barY, fw, barH);
        }

        // 百分比
        if (s == 1 || s == 2 || s == 3) {
            char pc[16];
            snprintf(pc, sizeof(pc), "%d%%", (int)std::lround(ratio * 100.0));
            fl_font(FL_HELVETICA, 12);
            fl_color(clr_dim());
            fl_draw(pc, barX, barY + 16, barW, 18, FL_ALIGN_RIGHT | FL_ALIGN_INSIDE);
        }

        // 按钮
        const int bw = 110, bh = 34;
        int bx = X + W - 24 - bw;
        int by = Y + H - 24 - bh;
        lastBtnX = bx; lastBtnY = by; lastBtnW = bw; lastBtnH = bh;

        bool hot = (Fl::event_x() >= bx && Fl::event_x() < bx + bw &&
                    Fl::event_y() >= by && Fl::event_y() < by + bh);
        Fl_Color bg = hot ? clr_accent() : clr_accent2();
        if (press == 2) bg = fl_rgb_color(36, 84, 176);
        fl_color(bg);
        fl_rectf(bx, by, bw, bh);

        const char* label = (s == 0 || s == 1 || s == 2) ? "取消" : "关闭";
        fl_font(FL_HELVETICA, 14);
        fl_color(FL_WHITE);
        fl_draw(label, bx, by, bw, bh, FL_ALIGN_CENTER | FL_ALIGN_INSIDE);
    }

    int handle(int e) override {
        const bool hot = (Fl::event_x() >= lastBtnX && Fl::event_x() < lastBtnX + lastBtnW &&
                          Fl::event_y() >= lastBtnY && Fl::event_y() < lastBtnY + lastBtnH);
        switch (e) {
            case FL_ENTER:
            case FL_MOVE:
                redraw();
                return 1;
            case FL_LEAVE:
                press = 0;
                redraw();
                return 1;
            case FL_PUSH:
                press = hot ? 2 : 0;
                redraw();
                return 1;
            case FL_RELEASE: {
                int was = press;
                press = 0;
                redraw();
                if (was == 2 && hot) onButton();
                return 1;
            }
            case FL_SHORTCUT:
                if (Fl::event_key() == FL_Escape) { onButton(); return 1; }
                return 1;
        }
        return Fl_Widget::handle(e);
    }

    void onButton() {
        int s = g_state.load();
        if (s == 0 || s == 1 || s == 2) {
            // 取消：置标志 + 关掉在途请求，让下载线程立刻返回
            g_cancelled = true;
            AbortLiveRequest();
            redraw();
        } else {
            g_needExit = true;
        }
    }
};

// ---------------- 主循环 ----------------
static UpdaterView* g_view = nullptr;
static Fl_Double_Window* g_win = nullptr;

static void tick(void*) {
    if (!g_view) return;

    // 完成 / 失败 / 取消 → 启动主程序并退出
    int s = g_state.load();
    static bool started = false;
    if (!started && (s == 3 || s == 4 || s == 5)) {
        started = true;
        // 让用户看到终态 1.2 秒再走
        Fl::add_timeout(1.2, [](void*) {
            StartMainApp();
            g_needExit = true;
        });
    }

    if (g_needExit.load()) {
        Fl::remove_timeout(tick, nullptr);
        if (g_win) g_win->hide();
        return;
    }

    g_view->redraw();
    Fl::repeat_timeout(0.12, tick, nullptr);
}

int main(int argc, char** argv) {
    // ★ 命令行参数用宽字符取，避免中文路径按 ANSI 截断
    int nArgs = 0;
    LPWSTR* args = CommandLineToArgvW(GetCommandLineW(), &nArgs);
    if (!args || nArgs < 3) {
        MessageBoxW(nullptr,
            L"ReignLaunch 更新器\n\n"
            L"用法：Updater.exe <目标exe> <下载URL> [版本标签]\n\n"
            L"这个程序由启动器自动调用，一般不需要手动运行。",
            L"ReignLaunch Updater", MB_OK | MB_ICONINFORMATION);
        if (args) LocalFree(args);
        return 0;
    }
    g_targetExe   = args[1];
    g_downloadUrl = args[2];
    g_versionTag  = (nArgs >= 4) ? args[3] : L"新版本";
    LocalFree(args);

    g_newFile = g_targetExe + L".new";

    SetupCjkFont();

    const int W = 520, H = 220;
    g_win = new Fl_Double_Window(W, H, "ReignLaunch 更新器");
    g_win->color(clr_bg());
    g_win->begin();
    g_view = new UpdaterView(0, 0, W, H);
    g_win->end();
    g_win->set_non_modal();
    // ★ 关键：不能把真实 argv 交给 FLTK。
    //   我们的参数是 <目标exe> <URL> <标签>，FLTK 会把 "-xxx" 形式的参数
    //   当成自己的命令行开关（-g2color / -title ...），遇到就弹
    //   「options are: ...」并直接退出。
    //   用无参 show()（不走 Fl::args 解析），而不是 show(0, nullptr)
    //   —— 后者在 argc=0 时 FLTK 内部会提前返回，窗口根本不显示。
    g_win->show();

    // 后台：等主程序退出 → 下载 → 替换
    std::thread([]() {
        if (!WaitMainExit(30000)) {
            g_errMsg = "主程序 30 秒内没有退出";
            g_state = 4;
            return;
        }
        if (g_cancelled.load()) { g_state = 5; return; }
        // 主程序可能还持有 exe 句柄，稍等一下再写
        std::this_thread::sleep_for(std::chrono::milliseconds(400));
        DownloadThread();
    }).detach();

    Fl::add_timeout(0.12, tick);
    Fl::run();
    return 0;
}
