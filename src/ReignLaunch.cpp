
//  ReignLaunch — Minecraft 启动器   (仅支持 Windows x64)
// ============================================================================

#ifndef _WIN32
#  error "ReignLaunch only supports Windows. Linux/macOS port is planned."
#endif
#if defined(_WIN32) && !defined(_WIN64)
#  error "ReignLaunch requires 64-bit toolchain (x86_64)."
#endif

#define WIN32_LEAN_AND_MEAN
#include <windows.h>
#include <shellapi.h>
#include <objidl.h>
#include <gdiplus.h>
#include <windowsx.h>
#include <commctrl.h>
#include <commdlg.h>
#include <shlobj.h>
#include <winhttp.h>
#include <dwmapi.h>

#include <algorithm>
#include <atomic>
#include <chrono>
#include <cstdlib>
#include <cwchar>
#include <filesystem>
#include <fstream>
#include <regex>
#include <functional>
#include <map>
#include <set>
#include <mutex>
#include <sstream>
#include <string>
#include <thread>
#include <unordered_set>
#include <vector>

#include "json.hpp"
#include <FL/Fl.H>
#include <FL/Fl_Double_Window.H>
#include <FL/Fl_Box.H>
#include <FL/Fl_Button.H>
#include <FL/Fl_Input.H>
#include <FL/Fl_Choice.H>
#include <FL/Fl_Window.H>
#include <FL/Fl_Hold_Browser.H>
#include <FL/Fl_Scroll.H>
#include <FL/Fl_Group.H>
#include <FL/fl_ask.H>
#include <FL/Fl_Native_File_Chooser.H>
#include <FL/fl_draw.H>
#include <FL/x.H>   // fl_xid()

#include "miniz.h"

// ★ libcurl（静态链接，见 third_party/curl）
#define CURL_STATICLIB
#include <curl/curl.h>

#include <memory>
#include <cmath>

namespace fs = std::filesystem;
using json = nlohmann::json;

// ============================================================================
//  第一部分：类型与全局状态
// ============================================================================
#define IDR_AUTHLIB    101
#define IDI_APP        100

// ============================ 页面 ============================
enum Page {
    PAGE_LAUNCH = 0, PAGE_USER = 1, PAGE_SETTINGS = 2,
    PAGE_ABOUT = 3, PAGE_INSTANCES = 4, PAGE_DOWNLOAD = 5, PAGE_MODS = 6
};

// ============================ 配置 ============================
struct Account {
    std::string type;    // offline / thirdparty / microsoft
    std::string name;
    std::string server;
    std::string token;
    std::string uuid;
    std::string skin;    // 该账户的皮肤 PNG
    std::string refresh; // 微软账号的 refresh_token
    std::string clientToken;   // 第三方 Yggdrasil 的 clientToken（重连/刷新需要）
};

struct Config {
    std::vector<Account> accounts;
    int activeAcc = -1;
    std::string gameDir;
    std::string skinPath;
    int  isoMode = 0;
    int  dlThreads = 16;
    std::string extraJvm;
    std::string extraGame;
    int  dlSource = 0;               // 0=自动 1=仅官方 2=仅镜像
    int  winMode = 0;                // 0=窗口 1=最大化 2=全屏
    std::string javaPath;
    int         maxMemMB = 4096;
    std::string playerName = "Steve";

    std::string authType = "offline";   // offline | thirdparty | microsoft
    std::string authServer;
    std::string authToken;
    std::string authClientToken;
    std::string authName;
    std::string authUuid;
    std::string authlibPath;

    std::string cfProxy;   // 自定义中转站（默认空，走官方 API 优先）
std::string cfApiKey;   // 运行时从加密串解密填入（见 CfApiKeyDecrypt）
    std::string msClientId = "00000000402b5328";
};

// ============================ 路径安全包装 ============================
// g_cfg.gameDir 为空时 fs::u8path("") 在部分 MinGW 版本会抛异常导致闪退。
// 统一用这两个函数代替直接调用 u8path。
static fs::path SafePath(const std::string& u8) {
    if (u8.empty()) return fs::path();
    return fs::u8path(u8);
}


// ============================ 全局状态（逻辑侧）============================

extern Config      g_cfg;
extern std::string g_dataDir;
extern std::string g_cfgPath;

// g_cfg.gameDir 的安全版本（空字符串时返回空 path，不抛异常）
static fs::path GameDirPath() { return SafePath(g_cfg.gameDir); }

extern std::vector<std::string> g_versions;
extern int         g_selVersion;
extern Page        g_page;
extern std::atomic<bool> g_launching;
extern std::atomic<bool> g_appClosing;   // 程序正在退出，后台线程应尽快返回
// 工作线程下载完成后不直接改 g_versions（会和 UI 线程遍历冲突），
// 而是置这个标志，由 ui_tick 在 UI 线程里调 ScanVersions()。
extern std::atomic<bool> g_needScanVersions;

extern std::atomic<int>  g_progState;   // 0空闲 1补全 2启动
extern std::atomic<int>  g_progCur;
extern std::atomic<int>  g_progTotal;
extern std::atomic<int>  g_stepCur;     // 已完成步骤 0..4
extern std::atomic<int>  g_progStep;
extern std::atomic<bool>  g_gameCrashed;
extern std::atomic<int>   g_gameExitCode;
extern std::mutex         g_crashMtx;
extern std::string        g_crashDetail;
extern std::mutex        g_opMtx;
extern std::string       g_opText;
extern std::atomic<bool> g_cancelLaunch;

extern DWORD        g_overlayDoneTick;

extern std::wstring g_status;           // 界面提示文字（UI 层负责显示）
extern std::mutex   g_statusMtx;        // 保护 g_status 的跨线程读写
void SetStatus(const std::wstring& s);  // 线程安全地写提示文字
std::wstring GetStatus();               // 线程安全地取一份副本
extern std::atomic<bool> g_gameShown;      // 游戏窗口已出现（浮层完成判定用）
extern std::atomic<bool> g_scanWorker;     // 版本扫描线程在跑
extern std::atomic<bool> g_dirCandWorker;  // 目录候选扫描线程在跑
extern std::atomic<bool> g_javaCandWorker; // Java 候选扫描线程在跑
extern std::mutex   g_statusMtx;        // 保护 g_status 的跨线程读写
void SetStatus(const std::wstring& s);  // 线程安全地写提示文字
std::wstring GetStatus();               // 线程安全地取一份副本
extern std::atomic<bool> g_gameShown;   // 游戏窗口已出现（浮层完成判定用）
extern std::atomic<bool> g_scanWorker;  // 版本扫描线程在跑
extern std::atomic<bool> g_dirCandWorker;  // 目录候选扫描线程在跑
extern std::atomic<bool> g_javaCandWorker; // Java 候选扫描线程在跑

// 窗口句柄：核心逻辑用它 PostMessage 通知 UI。FLTK 版可设为 nullptr。
extern HWND g_hwnd;

// ============================ 消息 ============================
#define WM_APP_DONE      (WM_APP + 1)
#define WM_APP_ERROR     (WM_APP + 2)
#define WM_APP_NEEDJAVA  (WM_APP + 9)
#define WM_APP_UPD       (WM_APP + 11)
#define WM_APP_SYNCUI    (WM_APP + 12)


// 对外 API 见 core_api.h（需在 core_state.h 之后包含）


// ============================================================================
//  第二部分：共享数据结构
// ============================================================================
//  core_state.h — ReignLaunch 逻辑层共享状态与数据结构
//  被 core.h（对外）与 core.cpp（实现）共同包含
// ============================================================================

// ---------------- 版本清单 ----------------
struct McVer {
    std::string id, type, url, date;
};

// ---------------- 模组 ----------------
struct ModHit { std::string slug, title, desc; std::string iconUrl; long long downloads = 0; int source = 0; };   // source: 0=Modrinth 1=CurseForge

// ---------------- 认证 ----------------
struct AuthResult {
    bool ok = false;
    std::string err;
    std::string accessToken, clientToken, uuid, name;
};

// ---------------- 启动 ----------------
struct LaunchPlan {
    std::wstring javaPath, commandLine, workDir;
    int maxMem = 4096;
};

// ---------------- 下载 ----------------
struct DownloadStats { int existed = 0, downloaded = 0, failed = 0; };
struct DLTask { std::string url; fs::path dest; std::string label; std::string sha1; };

// ============================================================================
//  下载任务中心（瀑布流卡片 + 自动分组）
// ============================================================================
// 每个下载中的文件 = 一张独立卡片，按「游戏本体 / 依赖库 / 资源 / 模组」
// 自动分组。所有字段都由后台线程写、UI 线程读，用一把锁保护整体。
enum TaskGroup : int {
    TG_GAME = 0,     // 🟢 游戏本体（版本 json / client jar）
    TG_LIB  = 1,     // 🟡 依赖库（libraries / natives）
    TG_LOADER = 2,   // 🟣 加载器（Fabric / Quilt / Forge / NeoForge）
    TG_ADDON  = 3,   // 🟠 加载器配件（Fabric API / QSL）
    TG_ASSET = 4,    // 🔵 资源（assets / 材质包 / 光影）
    TG_COUNT
};

enum TaskState : int {
    TS_QUEUED = 0,   // 等待
    TS_DOWNLOADING,  // 下载中
    TS_VERIFY,       // 校验（SHA1）
    TS_DONE,         // 完成
    TS_FAILED,       // 失败
    TS_CANCELED      // 已取消
};

struct DlTaskItem {
    std::string key;          // 唯一标识（目标路径）
    std::string name;         // 显示名（文件名）
    TaskGroup   group = TG_LIB;
    TaskState   state = TS_QUEUED;
    long long   got = 0;      // 已下载字节
    long long   total = 0;    // 总字节（未知=0）
    double      speed = 0;    // B/s（滑动平均）
    long long   lastTick = 0; // 上次测速时间（GetTickCount64）
    long long   lastBytes = 0;
    std::string err;
};

static std::mutex              g_taskMtx;
static std::vector<DlTaskItem> g_tasks;
static std::atomic<int>        g_taskGen{ 0 };      // 每次新任务集 +1
static std::atomic<bool>       g_taskActive{ false };
static std::atomic<int>        g_taskDoneCnt{ 0 };
static std::atomic<int>        g_taskTotalCnt{ 0 };
static std::atomic<long long>  g_taskBytesGot{ 0 };
static std::atomic<long long>  g_taskBytesPerSec{ 0 };   // 总速度（字节/秒），避免 UI 加锁
static std::atomic<bool>      g_dlViewHidden{ false };   // 下载界面被手动隐藏
static std::atomic<long long>  g_taskBytesTotal{ 0 };
static std::atomic<bool>       g_taskPaused{ false };

// by 下载线程：把一个文件登记成任务（返回任务在列表中的下标）
static void TaskRefreshCounters();   // forward

static void TaskBegin(const std::string& destPath, const std::string& displayName,
                      TaskGroup g, long long total) {
    {
        std::lock_guard<std::mutex> lk(g_taskMtx);
        bool found = false;
        for (auto& t : g_tasks) {
            if (t.key == destPath) {
                t.state = TS_DOWNLOADING;
                t.got = 0;
                t.total = total;
                t.speed = 0;
                t.lastTick = (long long)GetTickCount64();
                t.lastBytes = 0;
                t.err.clear();
                found = true;
                break;
            }
        }
        if (!found) {
            DlTaskItem t;
            t.key = destPath;
            t.name = displayName;
            t.group = g;
            t.state = TS_DOWNLOADING;
            t.total = total;
            t.lastTick = (long long)GetTickCount64();
            g_tasks.push_back(std::move(t));
        }
    }
    TaskRefreshCounters();
}


// 进度更新（下载循环里高频调用，尽量轻）

static void TaskProgress(const std::string& destPath, long long got) {
    {
        std::lock_guard<std::mutex> lk(g_taskMtx);
        for (auto& t : g_tasks) {
            if (t.key != destPath) continue;
            t.got = got;
            long long now = (long long)GetTickCount64();
            long long dt = now - t.lastTick;
            if (dt >= 400) {
                double inst = (double)(got - t.lastBytes) * 1000.0 / (double)dt;
                t.speed = (t.speed <= 0.0) ? inst : (t.speed * 0.6 + inst * 0.4);
                t.lastTick = now;
                t.lastBytes = got;
            }
            break;
        }
    }
    TaskRefreshCounters();
}
static void TaskSetTotal(const std::string& destPath, long long total) {
    {
        std::lock_guard<std::mutex> lk(g_taskMtx);
        for (auto& t : g_tasks)
            if (t.key == destPath) { t.total = total; break; }
    }
    TaskRefreshCounters();
}

static void TaskFinish(const std::string& destPath, TaskState st) {
    {
        std::lock_guard<std::mutex> lk(g_taskMtx);
        for (auto& t : g_tasks) {
            if (t.key != destPath) continue;
            t.state = st;
            if (st == TS_DONE && t.total > 0) t.got = t.total;
            if (st == TS_DONE) t.speed = 0;
            break;
        }
    }
    TaskRefreshCounters();
}

static void TaskSetState(const std::string& destPath, TaskState st) {
    std::lock_guard<std::mutex> lk(g_taskMtx);
    for (auto& t : g_tasks)
        if (t.key == destPath) { t.state = st; return; }
}

// 开始一批新任务（清空旧列表）
static void TaskReset() {
    std::lock_guard<std::mutex> lk(g_taskMtx);
    g_tasks.clear();
    g_taskDoneCnt = 0;
    g_taskTotalCnt = 0;
    g_taskBytesGot = 0;
    g_taskBytesTotal = 0;
    g_taskPaused = false;
    ++g_taskGen;
    g_taskActive = true;
}

// 供 UI 线程取一份快照（避免长时间持锁）
// ★ 注意：任务多时（一次装上千个资源文件）每帧整份拷贝很贵，
//   UI 侧应尽量复用；这里只做最小的锁内拷贝。
static std::vector<DlTaskItem> TaskSnapshot() {
    std::lock_guard<std::mutex> lk(g_taskMtx);
    return g_tasks;
}

// 只取计数/字节（不拷列表），供绘制总览条
static void TaskAggregate(int& total, int& done, long long& got, long long& tot) {
    std::lock_guard<std::mutex> lk(g_taskMtx);
    total = (int)g_tasks.size();
    done = 0; got = 0; tot = 0;
    for (auto& t : g_tasks) {
        if (t.state == TS_DONE || t.state == TS_FAILED || t.state == TS_CANCELED) ++done;
        got += t.got;
        tot += t.total;
    }
}

static void TaskRefreshCounters() {
    std::lock_guard<std::mutex> lk(g_taskMtx);
    int done = 0, total = (int)g_tasks.size();
    long long got = 0, tot = 0;
    for (auto& t : g_tasks) {
        if (t.state == TS_DONE || t.state == TS_FAILED || t.state == TS_CANCELED) ++done;
        got += t.got;
        tot += t.total;
    }
    g_taskDoneCnt = done;
    g_taskTotalCnt = total;
    g_taskBytesGot = got;
    g_taskBytesTotal = tot;
    long long sp = 0;
    for (auto& t : g_tasks) if (t.state == TS_DOWNLOADING) sp += (long long)t.speed;
    g_taskBytesPerSec = sp;
}

// ---------------- Java 候选 ----------------
struct Cand { std::string path; std::string label; };

// ============================ 全局状态 ============================
extern std::vector<McVer> g_mcVers;
extern std::atomic<int>   g_mcVersState;
extern std::atomic<int>   g_mcVersProg;
extern std::atomic<int>   g_modProg;
extern int                g_dlFilter;
extern std::vector<int>   g_dlView;
extern int                g_dlSel;
extern bool               g_dlDetail;
extern std::string        g_dlDetailMc;

extern std::atomic<int>   g_ldState[4];
extern std::wstring       g_ldVer[4];
extern int                g_dlLoader;
extern std::vector<std::string> g_ldVers;
extern std::vector<std::string> g_ldFiles;
extern int                g_ldSel;
extern std::atomic<int>   g_ldVersState;
extern std::atomic<int>   g_ldGen;

extern std::atomic<bool>  g_dlBusy;
extern std::atomic<bool>  g_dlCancel;

extern std::atomic<int>   g_userMode;

extern std::vector<ModHit>      g_modHits;
extern std::mutex          g_modHitsMutex;   // 保护 g_modHits（后台线程写）
extern std::vector<std::string> g_modFiles;
extern bool               g_modDetail;
extern std::string        g_modDetailSlug, g_modDetailTitle, g_modDetailDesc;
struct ModFile;
extern std::vector<std::string> g_modVerNames;
extern std::vector<ModFile>     g_modVerFiles;
extern std::mutex                g_modVerMutex;
extern std::atomic<int>   g_modVerState;
extern std::atomic<int>   g_modVerGen;   // 防止旧请求覆盖新结果
extern int                g_modVerSel;
extern std::atomic<int>   g_modState;
extern std::atomic<int>   g_modGen;
extern int                g_modRunGen;
extern std::atomic<bool>  g_cfFallback;
extern int                g_modSel;
extern int                g_modFileSel;
extern int                g_modTab;
extern int                g_modSource;
extern int                g_modCat;      // 0=Mod 1=整合包 2=数据包 3=资源包 4=光影包
extern int                g_dlSection;
extern int                g_instTab;

extern std::vector<Cand>  g_dirCands, g_javaCands;

// 下载进度（UI 读取）
extern std::atomic<long long> g_dlBytes;
extern std::wstring           g_dlTarget;
extern long long              g_dlLastBytes;
extern DWORD                  g_dlLastTick;
extern double                 g_dlSpeed;

// 游戏进程
extern HANDLE             g_gameProc;
extern std::atomic<DWORD> g_gamePid;
extern std::mutex         g_gameProcMtx;   // 保护 g_gameProc 的替换 / 释放
void GameProcClose();                      // 退出时释放游戏进程句柄

// 列表滚动位置（UI 用，但放在这里共享）
extern int g_listScroll;

// 登录状态
extern std::atomic<int> g_loginState;   // 0空闲 1进行中 2成功 3失败


// ============================================================================
//  第三部分：对外接口声明
// ============================================================================
//  core_api.h — ReignLaunch 逻辑层对外接口
//  使用前需先包含 core_state.h（提供 DLTask / DownloadStats / AuthResult 等类型）
// ============================================================================

// ============================ 对外 API ============================
// 核心逻辑全部以普通函数导出，UI 层直接调用（无需 static）

std::wstring U8ToW(const std::string& s);
std::string  WToU8(const std::wstring& w);
bool         FileExists(const fs::path& p);
bool         DirExists(const fs::path& p);
std::string  TrimSlash(std::string s);
std::string  ExtractEmbeddedAuthlib();
std::string  DetectAuthlib();
std::string  DetectJava();
std::string  DetectGameDir();

void         Log(const std::string& s);
std::string  LogTail(int n);

void         SaveConfig();
void         LoadConfig();


void         ScanVersions();
json         ReadJsonFile(const fs::path& p);
json         ResolveVersion(const std::string& id, int depth = 0);
bool         RulesAllow(const json& rules);
bool         ShouldIsolate(const std::string& id, const fs::path& mcDir);
bool         IsModdedInstance(const std::string& id, const fs::path& mcDir);

bool         ExtractZip(const fs::path& zip, const fs::path& outDir);
std::string  Sha1Hex(const std::vector<unsigned char>& data);
std::string  Sha1OfFile(const fs::path& p);
std::string  ToMirror(std::string url);
bool         HttpRequest(const std::string& urlU8, const std::string& method,
                         const std::string& body, const std::string& contentType,
                         std::vector<unsigned char>& out, std::string& err);
bool         DownloadFile(const std::string& url, const fs::path& dest, std::string& err);
void         RunDownloads(std::vector<DLTask>& tasks, DownloadStats& st, int threads = 0);
void         DownloadMissing(const std::string& versionId, DownloadStats& st);
int          CountMissing(const std::string& versionId);

AuthResult   YggdrasilLogin(const std::string& serverRaw, const std::string& user, const std::string& pass);
std::string  OfflineUUID(const std::string& name);
int          UpsertAccount(const std::string& type, const std::string& name,
                           const std::string& server = "", const std::string& token = "",
                           const std::string& uuid = "");
std::string  CurrentPlayerName();
void         CaptureActiveAccount();

std::string  JavaVersionOf(const fs::path& javaw);
int          RequiredJavaMajor(const std::string& id);
std::string  PickJavaFor(int need);
bool         InstallJava(int need);
fs::path     FindJavaIn(const fs::path& root);
void         RefreshJavaCands();
void         RefreshDirCands();

bool         BuildLaunchPlan(const std::string& versionId, LaunchPlan& plan, std::string& error);

// 启动（在工作线程里调用）
void         InstallVersionThread(std::string id, std::string url, std::string instName = "");  // 安装版本
static std::string CfApiKeyDecrypt();   // 前置声明（定义在后面）
void         FetchManifestThread();                                  // 拉取版本清单
void         FetchLoaderVersThread(int kind, int gen);               // 拉取加载器版本
void         InstallMetaLoaderThread(std::string mc, bool quilt, std::string wantVer);   // Fabric/Quilt
void         InstallInstallerThread(std::string mc, bool neo, std::string wantVer);      // Forge/NeoForge
void         LaunchThread(std::string versionId);      // 实际启动线程
void         MicrosoftLoginThread();                   // 微软登录线程
void         LaunchGame(std::string versionId);
void         MicrosoftLoginSimple();      // 微软设备码登录

// 账户操作（由 core_extra.cpp 提供）
void         CreateOfflineAccount(const std::string& name);
bool         ThirdPartyLogin(const std::string& server, const std::string& user,
                             const std::string& pass, std::string& err);
void         SelectAccount(int idx);
void         RemoveAccount(int idx);

// 杂项
void         ReloadVersions();
void         SetGameDir(const std::string& dir);


// 模组
fs::path     InstanceModsDir();
std::string  CurrentMcVersion();
std::string  CurrentLoaderTag();
void         RefreshInstalledMods();
fs::path     ModsDirOf(const std::string& versionId);
std::vector<std::string> ListModsOf(const std::string& versionId);
void         ToggleModIn(const std::string& versionId, const std::string& fileName, std::string& err);
bool         DeleteModIn(const std::string& versionId, const std::string& fileName, std::string& err);

void         ToggleMod(const std::string& fileName, std::string& err);
bool         DeleteMod(const std::string& fileName, std::string& err);

// ============================================================================
//  第四部分：界面主题（配色 / 中文修复 / 绘制辅助）
// ============================================================================
//  ui_theme.h — FLTK 主题（配色与原 Win32 版一致）+ 中文字体修复
// ============================================================================

// 配色（与 Win32 版 C_* 一一对应）
inline Fl_Color clr_sidebar() { return fl_rgb_color(30, 31, 35); }   // 侧边栏底色
inline Fl_Color clr_bg()       { return fl_rgb_color(24, 25, 28); }   // C_BG
inline Fl_Color clr_inputbg()  { return fl_rgb_color(36, 38, 42); }   // C_INPUTBG
inline Fl_Color clr_header()   { return fl_rgb_color(31, 33, 37); }   // C_HEADER
inline Fl_Color clr_card()     { return fl_rgb_color(45, 48, 53); }   // C_CARD
inline Fl_Color clr_card_sel() { return fl_rgb_color(58, 62, 70); }   // C_CARD_SEL
inline Fl_Color clr_accent()   { return fl_rgb_color(37, 99, 235); }  // C_ACCENT
inline Fl_Color clr_accent2()  { return fl_rgb_color(59, 130, 246); } // C_ACCENT2
inline Fl_Color clr_text()     { return fl_rgb_color(232, 234, 237); }// C_TEXT
inline Fl_Color clr_dim()      { return fl_rgb_color(150, 155, 162); }// C_DIM
inline Fl_Color clr_ok()       { return fl_rgb_color(74, 222, 128); } // C_OK
inline Fl_Color clr_err()      { return fl_rgb_color(248, 113, 113); }// C_ERR

// ============================================================================
//  中文字体修复
//
//  问题根因：FLTK 默认用 FL_HELVETICA（Arial）绘制，Arial 不含汉字，
//  Windows GDI 会回退到别的字体，但 fl_width() 仍按半角算宽度。
//  结果：中文被裁成半个字，显示成 "?"（这就是"乱码没显示完全"）。
//
//  修法：把 FL_HELVETICA 槽位重映射到系统自带的中文字体。
// ============================================================================
inline void setup_cjk_fonts() {
    // 按优先级尝试（Win10/11 前两个一定存在）
    const char* candidates[] = {
        "Microsoft YaHei UI",
        "Microsoft YaHei",
        "SimHei",
        "SimSun",
        "Noto Sans CJK SC",
    };

    auto try_font = [](Fl_Font slot, const char* name) -> bool {
        Fl::set_font(slot, name);
        int attrs = 0;
        const char* got = Fl::get_font_name(slot, &attrs);
        if (!got) return false;
        // 名字能对上才算成功（FLTK 对不存在的字体静默保留旧名）
        return std::string(got).find(name) != std::string::npos ||
               std::string(name).find(got) != std::string::npos;
    };

    Fl_Font slots[4] = { FL_HELVETICA, FL_HELVETICA_BOLD,
                         FL_HELVETICA_ITALIC, FL_HELVETICA_BOLD_ITALIC };
    for (Fl_Font slot : slots) {
        for (const char* name : candidates) {
            if (try_font(slot, name)) break;
        }
    }
    // 等宽字体槽（日志之类）
    Fl::set_font(FL_COURIER, "Consolas");
    Fl::set_font(FL_SCREEN,  "Consolas");
}

// ============================================================================
//  绘制辅助
// ============================================================================
inline void fill_round_rect(int x, int y, int w, int h, int r, Fl_Color c) {
    if (w <= 0 || h <= 0) return;
    if (r * 2 > w) r = w / 2;
    if (r * 2 > h) r = h / 2;
    fl_color(c);
    if (r <= 0) { fl_rectf(x, y, w, h); return; }

    // 主体十字（不留缝）
    fl_rectf(x + r, y, w - r * 2, h);
    fl_rectf(x, y + r, r, h - r * 2);
    fl_rectf(x + w - r, y + r, r, h - r * 2);

    // 四角用 fl_pie 填充（已验证可靠）
    int d = r * 2;
    fl_pie(x,           y,           d, d,  90, 180);   // 左上
    fl_pie(x + w - d,   y,           d, d,   0,  90);   // 右上
    fl_pie(x + w - d,   y + h - d,   d, d, 270, 360);   // 右下
    fl_pie(x,           y + h - d,   d, d, 180, 270);   // 左下
}

inline void stroke_round_rect(int x, int y, int w, int h, int r, Fl_Color c) {
    fl_color(c);
    fl_line_style(FL_SOLID, 1);
    fl_arc(x, y, r * 2, r * 2, 90, 180);
    fl_arc(x + w - r * 2, y, r * 2, r * 2, 270, 360);
    fl_arc(x + w - r * 2, y + h - r * 2, r * 2, r * 2, 0, 90);
    fl_arc(x, y + h - r * 2, r * 2, r * 2, 180, 270);
    fl_line(x + r, y, x + w - r, y);
    fl_line(x + w, y + r, x + w, y + h - r);
    fl_line(x + r, y + h, x + w - r, y + h);
    fl_line(x, y + r, x, y + h - r);
    fl_line_style(0, 0);
}

// ---- UTF-8 字符宽度工具 ----
inline size_t utf8_char_len(unsigned char c) {
    if ((c & 0x80) == 0x00) return 1;
    if ((c & 0xE0) == 0xC0) return 2;
    if ((c & 0xF0) == 0xE0) return 3;
    if ((c & 0xF8) == 0xF0) return 4;
    return 1;   // 非法字节按 1 处理
}

// 按「完整字符」截断到指定像素宽度，超出补省略号
// UTF-8 安全截断：按「字符」而不是「字节」截断，避免把汉字切成半个
inline std::string utf8_truncate(const std::string& s, size_t maxChars,
                                 const char* ellipsis = "…") {
    size_t i = 0, n = 0;
    while (i < s.size() && n < maxChars) {
        size_t len = utf8_char_len((unsigned char)s[i]);
        if (i + len > s.size()) break;
        i += len;
        ++n;
    }
    if (i >= s.size()) return s;      // 没超长，原样返回
    return s.substr(0, i) + ellipsis;
}

inline std::string utf8_ellipsize(const std::string& s, int pt, int maxW) {
    fl_font(FL_HELVETICA, pt);
    if (maxW <= 0) return "";
    if ((int)fl_width(s.c_str()) <= maxW) return s;

    int ellW = (int)fl_width("...");
    int budget = maxW - ellW;
    if (budget <= 0) return "";

    std::string out;
    size_t i = 0;
    while (i < s.size()) {
        size_t len = utf8_char_len((unsigned char)s[i]);
        if (i + len > s.size()) break;
        std::string next = out + s.substr(i, len);
        if ((int)fl_width(next.c_str()) > budget) break;
        out = next;
        i += len;
    }
    return out.empty() ? "" : (out + "...");
}

// ★ 安全转换：Fl_Input::value() 等可能返回 nullptr，
//   直接用它构造 std::string 会抛 std::logic_error 把进程带崩。
inline std::string safe_str(const char* s) { return s ? std::string(s) : std::string(); }

// 单行文字：垂直居中；宽度够就整行画，不够就按完整字符截断
inline void draw_text(int x, int y, int w, int h, const char* s, Fl_Color c, int pt = 15) {
    if (!s || !*s || w <= 0 || h <= 0) return;
    fl_font(FL_HELVETICA, pt);
    std::string src(s);
    std::string out = ((int)fl_width(s) <= w) ? src : utf8_ellipsize(src, pt, w);
    if (out.empty()) return;
    fl_color(c);
    // 基线 = 区域顶部 + (高度 + 行高)/2 - descent，保证视觉垂直居中
    int by = y + (h + fl_height()) / 2 - fl_descent();
    fl_draw(out.c_str(), x, by);
}
inline void draw_text(int x, int y, int w, int h, const std::string& s, Fl_Color c, int pt = 15) {
    draw_text(x, y, w, h, s.c_str(), c, pt);
}

// 右对齐版本（列表里的日期列用）
inline void draw_text_right(int x, int y, int w, int h, const std::string& s, Fl_Color c, int pt = 15) {
    if (s.empty() || w <= 0 || h <= 0) return;
    fl_font(FL_HELVETICA, pt);
    std::string cut = utf8_ellipsize(s, pt, w);
    if (cut.empty()) return;
    fl_color(c);
    int tw = (int)fl_width(cut.c_str());
    int by = y + (h + fl_height()) / 2 - fl_descent();
    fl_draw(cut.c_str(), x + w - tw, by);
}

// 居中版本（按钮文字都走这里）
inline void draw_text_center(int x, int y, int w, int h, const std::string& s, Fl_Color c, int pt = 15) {
    if (s.empty() || w <= 0 || h <= 0) return;
    fl_font(FL_HELVETICA, pt);
    std::string cut = utf8_ellipsize(s, pt, w);
    if (cut.empty()) return;
    fl_color(c);
    int tw = (int)fl_width(cut.c_str());
    int bx = x + (w - tw) / 2;
    int by = y + (h + fl_height()) / 2 - fl_descent();
    fl_draw(cut.c_str(), bx, by);
}

// wstring → UTF-8
inline std::string w2u(const std::wstring& w) {
    if (w.empty()) return {};
    int n = (int)w.size() * 4 + 4;
    std::string out(n, '\0');
    int r = WideCharToMultiByte(CP_UTF8, 0, w.c_str(), (int)w.size(), &out[0], n, nullptr, nullptr);
    out.resize(r > 0 ? (size_t)r : 0);
    return out;
}

inline void draw_text(int x, int y, int w, int h, const std::wstring& s, Fl_Color c, int pt = 15) {
    draw_text(x, y, w, h, w2u(s), c, pt);
}

// ============================================================================
//  应用全局深色主题 + 中文字体
// ============================================================================
inline void apply_theme() {
    Fl::scheme(nullptr);
    Fl::background(24, 25, 28);
    Fl::background2(36, 38, 42);
    Fl::foreground(232, 234, 237);
    Fl::set_color(FL_SELECTION_COLOR, 37, 99, 235);
    setup_cjk_fonts();
}


// ============================================================================
//  第五部分：可复用滚动列表
// ============================================================================

//  矢量图标（全部用 fl_line / fl_arc / fl_pie 手绘，无外部资源）
// ============================================================================
static inline void iconStroke(Fl_Color c, int w = 2) {
    fl_color(c);
    fl_line_style(FL_SOLID, w);
}

// 画笔/换皮肤：一支斜放的笔 + 底部笔尖
static inline void drawIconBrush(int cx, int cy, int size, Fl_Color c) {
    int h = size / 2;
    iconStroke(c, 2);

    // 笔身（斜线）
    fl_line(cx - h + 2, cy + h - 2, cx + h - 4, cy - h + 4);
    // 笔身加粗：再画一条平行线
    fl_line(cx - h + 4, cy + h - 1, cx + h - 2, cy - h + 6);
    // 笔尖端（三角）
    fl_color(c);
    fl_begin_polygon();
    fl_vertex(cx - h + 1, cy + h - 1);
    fl_vertex(cx - h + 6, cy + h - 3);
    fl_vertex(cx - h + 3, cy + h - 6);
    fl_end_polygon();
    // 顶部笔帽
    fl_line(cx + h - 5, cy - h + 3, cx + h - 2, cy - h + 6);

    fl_line_style(0, 0);
}

// 垃圾桶/删除：桶身 + 桶盖 + 提手 + 两条竖线
static inline void drawIconTrash(int cx, int cy, int size, Fl_Color c) {
    int h = size / 2;
    iconStroke(c, 2);

    // 桶盖
    fl_line(cx - h + 2, cy - h + 5, cx + h - 2, cy - h + 5);
    // 提手
    fl_line(cx - 3, cy - h + 5, cx - 3, cy - h + 2);
    fl_line(cx + 3, cy - h + 5, cx + 3, cy - h + 2);
    fl_line(cx - 3, cy - h + 2, cx + 3, cy - h + 2);
    // 桶身（上宽下窄）
    fl_line(cx - h + 3, cy - h + 5, cx - h + 5, cy + h - 2);
    fl_line(cx + h - 3, cy - h + 5, cx + h - 5, cy + h - 2);
    fl_line(cx - h + 5, cy + h - 2, cx + h - 5, cy + h - 2);
    // 内部竖线
    fl_line(cx - 2, cy - h + 9, cx - 1, cy + h - 5);
    fl_line(cx + 2, cy - h + 9, cx + 1, cy + h - 5);

    fl_line_style(0, 0);
}

// 刷新：两段圆弧 + 两个箭头
static inline void drawIconRefresh(int cx, int cy, int size, Fl_Color c) {
    int r = size / 2;
    iconStroke(c, 2);

    // 上面弧（从左到右）
    fl_arc(cx - r, cy - r, r * 2, r * 2, 30, 330);
    // 下面弧（补另一半，形成完整圆环）
    fl_arc(cx - r, cy - r, r * 2, r * 2, 210, 510);

    // 箭头 1（右上）
    fl_color(c);
    fl_begin_polygon();
    fl_vertex(cx + r - 2, cy - r - 1);
    fl_vertex(cx + r + 4, cy - r + 3);
    fl_vertex(cx + r - 2, cy - r + 7);
    fl_end_polygon();

    // 箭头 2（左下，反向）
    fl_begin_polygon();
    fl_vertex(cx - r + 2, cy + r + 1);
    fl_vertex(cx - r - 4, cy + r - 3);
    fl_vertex(cx - r + 2, cy + r - 7);
    fl_end_polygon();

    fl_line_style(0, 0);
}

// 全局矩形命中（供 row drawer 使用，不依赖页面实例）
// 拉取进度文字（纯百分比，不画进度条）
static std::string pctText(const char* what, int pct) {
    if (pct < 0) pct = 0;
    if (pct > 100) pct = 100;
    return std::string(what) + " " + std::to_string(pct) + "%";
}

static inline bool inRectRaw(int rx, int ry, int rw, int rh) {
    int mx = Fl::event_x(), my = Fl::event_y();
    return mx >= rx && mx < rx + rw && my >= ry && my < ry + rh;
}

class RowList : public Fl_Widget {
public:
    using Drawer = std::function<void(RowList*, int, int, int, int, int, bool)>;
    // 行内按钮命中：返回 0=非按钮 1=按钮A(删除) 2=按钮B(换皮肤)
    using HitTester = std::function<int(RowList*, int row, int relX, int rowW)>;
    using BtnCb    = std::function<void(RowList*, int row, int btn)>;

    HitTester hitTester_;
    BtnCb     btnCb_;
    int       pressedBtn_ = 0;
    int       pressedRow_ = -1;
    void setHitTester(HitTester f) { hitTester_ = std::move(f); }
    void setBtnCallback(BtnCb f) { btnCb_ = std::move(f); }
    bool ignored = false;   // true 时完全不绘制、不响应

    RowList(int X, int Y, int W, int H, const char* L = nullptr)
        : Fl_Widget(X, Y, W, H, L) {
        box(FL_NO_BOX);
        color(clr_bg());
    }

    void setRowHeight(int h) { rowH_ = h; redraw(); }
    int  rowHeight() const { return rowH_; }
    void setDrawer(Drawer d) { drawer_ = std::move(d); redraw(); }
    void setMergeBottom(int px) { mergeBottom_ = px; }

    int count() const { return (int)rows_.size(); }
    int value() const { return sel_; }
    void value(int i) { sel_ = i; redraw(); }
    void clear() { rows_.clear(); sel_ = -1; scroll_ = 0; redraw(); }

    void add(const std::string& text, const std::string& sub = {}) {
        rows_.push_back({ text, sub });
    }
    const std::string& label(int i) const {
        static const std::string empty;
        return (i >= 0 && i < (int)rows_.size()) ? rows_[i].first : empty;
    }
    const std::string& sub(int i) const {
        static const std::string empty;
        return (i >= 0 && i < (int)rows_.size()) ? rows_[i].second : empty;
    }

    int scroll() const { return scroll_; }
    void scroll(int v) { scroll_ = v; clampScroll(); redraw(); }

    void draw() override {
        if (ignored) return;
        fl_push_clip(x(), y(), w(), h());
        fill_round_rect(x(), y(), w(), h(), 0, color());

        int top = y();
        int bot = y() + h();
        int yy = top - scroll_;

        for (int i = 0; i < (int)rows_.size(); ++i) {
            if (yy + rowH_ > top && yy < bot) {
                bool sel = (i == sel_);
                if (drawer_) {
                    drawer_(this, i, x(), yy, w(), rowH_, sel);
                } else {
                    // 默认样式
                    fill_round_rect(x(), yy + 4, w(), rowH_ - 8, 8,
                                    sel ? clr_card_sel() : clr_card());
                    if (sel) fill_round_rect(x() + 2, yy + 12, 3, rowH_ - 24, 0, clr_accent2());
                    draw_text(x() + 18, yy + 4, w() - 36, rowH_ - 8,
                              rows_[i].first.c_str(),
                              sel ? clr_text() : clr_dim(), 15);
                }
            }
            yy += rowH_;
        }

        fl_pop_clip();
    }

    int handle(int e) override {
        if (ignored) return 0;
        switch (e) {
        case FL_PUSH: {
            // 按 FLTK 官方文档：PUSH 只记录状态，RELEASE 才触发回调
            // （回调里可能切页/清空本控件，PUSH 里触发会导致后续 RELEASE 访问野指针）
            pressed_ = -1;
            pressedBtn_ = 0;
            pressedRow_ = -1;
            if (Fl::event_button() == FL_LEFT_MOUSE) {
                int idx = hit(Fl::event_y());
                if (idx >= 0) {
                    pressed_ = idx;
                    pressedRow_ = idx;
                    if (hitTester_) pressedBtn_ = hitTester_(this, idx, Fl::event_x() - x(), w());
                    if (sel_ != idx) { sel_ = idx; redraw(); }
                }
            }
            return 1;
        }
        case FL_RELEASE: {
            if (pressed_ >= 0) {
                int idx  = pressed_;
                int btn  = pressedBtn_;   // ★ 先保存，再清空
                int prow = pressedRow_;
                pressed_ = -1;
                pressedBtn_ = 0;
                pressedRow_ = -1;
                if (hit(Fl::event_y()) == idx) {
                    // 行内按钮优先
                    if (btn != 0 && btnCb_) {
                        btnCb_(this, prow, btn);
                        return 1;
                    }
                    do_callback();
                    return 1;
                }
            }
            return 1;
        }
        case FL_DRAG:
            return 1;
        case FL_MOUSEWHEEL: {
            int maxS = maxScroll();
            if (maxS <= 0) return 1;
            scroll_ += Fl::event_dy() * rowH_;
            clampScroll();
            redraw();
            return 1;
        }
        case FL_ENTER:
            return 1;
        }
        return Fl_Widget::handle(e);
    }

private:
    struct Row { std::string first, second; };
    std::vector<Row> rows_;
    Drawer drawer_;
    int sel_ = -1;
    int pressed_ = -1;   // 按下时的行号（FL_RELEASE 时触发回调）
    int scroll_ = 0;
    int rowH_ = 52;
    int mergeBottom_ = 0;

    int visibleH() const { return h() - mergeBottom_; }

    int maxScroll() const {
        int contentH = (int)rows_.size() * rowH_;
        int v = visibleH();
        return contentH > v ? contentH - v : 0;
    }

    void clampScroll() {
        int m = maxScroll();
        if (scroll_ < 0) scroll_ = 0;
        if (scroll_ > m) scroll_ = m;
    }

    int hit(int py) const {
        int rel = py - y() + scroll_;
        if (rel < 0) return -1;
        int idx = rel / rowH_;
        return (idx >= 0 && idx < (int)rows_.size()) ? idx : -1;
    }
};


// ============================================================================
//  第六部分：沉浸式启动浮层
// ============================================================================
// clr_* / fill_round_rect / stroke_round_rect / draw_text / w2u

// ============================================================================
//  OverlayRoot — 浮层底下的「真透明」占位
//
//  被放在父窗口的第一个子控件、位置 (0,0)、尺寸等于父区域。FLTK 的叠加层会先画它
//  （半透明遮罩色），再画浮层，这就是真半透明。其余子控件仍由父窗口正常裁剪，
//  不受影响。
// ============================================================================
class OverlayRoot : public Fl_Widget {
public:
    explicit OverlayRoot(int X = 0, int Y = 0, const char* L = nullptr)
        : Fl_Widget(X, Y, 1, 1, L) {
        box(FL_NO_BOX);
        color(fl_rgb_color(18, 19, 22));
    }

    // ★ 半透明遮罩：用 2x2 点阵交错填充，露出约 25% 的原背景
    void draw() override {
        const int X = x(), Y = y(), W = w(), H = h();
        // 先铺一层很暗的底色（压暗但还能看到轮廓）
        fl_color(fl_rgb_color(24, 26, 30));
        fl_rectf(X, Y, W, H);

        // 再画棋盘格点阵 → 模拟 65% 浓度遮罩
        fl_color(color());
        for (int y = Y; y < Y + H; y += 2) {
            int row = (y - Y) / 2;
            int x0 = X + (row & 1);
            for (int x = x0; x < X + W; x += 2) {
                fl_point(x, y);
            }
        }
        // 横向补点，让密度更接近实心
        for (int y = Y + 1; y < Y + H; y += 2) {
            int row = (y - Y) / 2;
            int x0 = X + ((row & 1) ? 0 : 1);
            for (int x = x0; x < X + W; x += 2) {
                fl_point(x, y);
            }
        }
    }

    int handle(int) override { return 0; }
};

// ============================================================================
//  Overlay
// ============================================================================
class Overlay : public Fl_Widget {
public:
    // ---- 几何常量 ----
    static const int CARD_W = 460;    // 卡片宽
    static const int CARD_H = 200;    // 卡片高
    static const int CARD_R = 12;     // 圆角
    static const int BTN_W  = 88;     // 按钮宽
    static const int BTN_H  = 28;     // 按钮高

    // ---- 回调 ----
    std::function<void()> onCancel;   // 点「取消」
    std::function<void()> onFinish;   // 点「关闭」
    std::function<void()> onClose;    // 浮层被关闭（按钮或 hide()）时调用

    // ================================================================ 构造
    explicit Overlay(int X = 0, int Y = 0, int W = 0, int H = 0,
                     const char* L = nullptr)
        : Fl_Widget(X, Y, W, H, L) {
        box(FL_NO_BOX);
        color(clr_bg());
        align(FL_ALIGN_CENTER | FL_ALIGN_INSIDE);
        vis_ = 0;                    // 自己的标志，不碰 Fl_Widget::visible()
        done_.store(0);
        for (int i = 0; i < 4; ++i) stepDone_[i].store(0);
        if (W > 0 && H > 0) set_bounds(X, Y, W, H);
    }

    ~Overlay() override {
        leave_all();
        detach_root();
        if (parent()) parent()->remove(*this);
        clear_transparent_host();
    }

    // ================================================================ 显示
    // ================================ 错误模式 ================================
    // 游戏崩溃/异常退出时显示诊断信息
    bool errMode_ = false;
    int  errCode_ = 0;
    std::string errTitle_, errDetail_;
    int  errScroll_ = 0;

    void showError(const std::string& title, const std::string& detail, int code) {
        show(title);
        errMode_   = true;
        errCode_   = code;
        errTitle_  = title;
        errDetail_ = detail;
        errScroll_ = 0;
        done_.store(1);          // 不再显示「进行中」
        baseStep_ = 4;
        redrawHost();
    }

    void clearError() { errMode_ = false; errDetail_.clear(); errScroll_ = 0; }

    // ================================ 下载模式 ================================
    // 用于「下载并安装」时显示：文件数进度 + 下载速度 + 已下载量
    bool dlMode_ = false;
    long long dlLastBytes_ = 0;
    long long dlSpeed_ = 0;          // 字节/秒
    int       dlTick_ = 0;

    void showDownload(const std::string& name) {
        show(name);
        dlMode_ = true;
        dlLastBytes_ = 0;
        dlSpeed_ = 0;
        dlTick_ = 0;
        redrawHost();
    }

    void setDownloadDone() {
        dlMode_ = false;
        setDone();
    }

    // 每帧更新速度（由 tick_cb 调用）
    void updateSpeed() {
        if (!dlMode_) return;
        ++dlTick_;
        if (dlTick_ % 6 == 0) {   // 60fps 下约每 100ms 采样一次
            long long now = g_dlBytes.load();
            long long delta = now - dlLastBytes_;
            if (delta < 0) delta = 0;
            dlLastBytes_ = now;
            // 平滑：新值占 60%
            dlSpeed_ = (dlSpeed_ * 4 + delta * 6) / 10;
        }
    }

    static std::string fmtSize(long long b) {
        char buf[48];
        if (b >= 1073741824LL)      std::snprintf(buf, sizeof(buf), "%.2f GB", b / 1073741824.0);
        else if (b >= 1048576LL)    std::snprintf(buf, sizeof(buf), "%.1f MB", b / 1048576.0);
        else if (b >= 1024LL)       std::snprintf(buf, sizeof(buf), "%.0f KB", b / 1024.0);
        else                        std::snprintf(buf, sizeof(buf), "%lld B", b);
        return buf;
    }

    void show(const std::string& versionName) {
        Fl_Group* pg = parent();
        if (!pg) {                          // 没挂父窗口：挂到第一个窗口上
            Fl_Window* w = Fl::first_window();
            if (!w) return;
            w->add(this);
            pg = w;
        }
        suppress_transparent_host();

        version_   = versionName;
        done_.store(0);
        press_     = 0;
        baseStep_  = clampStep(g_stepCur.load());
        for (int i = 0; i < 4; ++i) stepDone_[i].store(baseStep_ > i ? 1 : 0);

        vis_ = 1;
        // ★ 保持自身在父容器最后一个（最顶层），遮罩在倒数第二
        if (parent() && parent()->child(parent()->children() - 1) != this) {
            Fl_Group* pp = parent();
            pp->remove(*this);
            pp->add(this);
        }
        Fl_Widget::show();
        fit_to(pg);
        start_anim();
        redrawHost();
    }

    // ================================================================ 隐藏
    void hide() {
        // ★ 防重入：onClose 回调里（main 中注册的 lambda）会再次调用 hide()。
        //   原实现先 vis_ = 0 再回调用 hide()，第二次进来因 vis_==0 直接返回、
        //   不会再回调 —— 但 onClose 里如果又触发一次 hide，两者互相调用
        //   就把主线程整个卡死在这里（点「取消」后界面无响应即此原因）。
        //   这里用 running 标志把重入彻底切断。
        if (!vis_ || hiding_) return;
        hiding_ = true;
        vis_   = 0;
        press_ = 0;
        leave_all();
        Fl_Widget::hide();
        detach_root();
        clear_transparent_host();
        redrawHost();
        auto cb = onClose;
        if (cb) cb();
        hiding_ = false;
    }

    bool visible() const { return vis_ != 0; }

    // ================================================================ 完成
    // 标记完成：四步全部画绿、按钮从「取消」变「关闭」
    bool isDone() const { return done_.load() != 0; }
    void setDone() {
        done_.store(1);
        baseStep_ = 4;
        for (int i = 0; i < 4; ++i) stepDone_[i].store(1);
        redrawHost();
    }

    bool done() const { return done_.load() != 0; }

    // ---- 额外的小工具 ----
    void setVersion(const std::string& v) { version_ = v; redrawHost(); }
    const std::string& version() const { return version_; }

    // 手动把已完成的步骤标为 n（0..4），仍保持「进行中」
    void setStep(int n) {
        int s = clampStep(n);
        baseStep_ = s;
        for (int i = 0; i < 4; ++i)
            if (s > i) stepDone_[i].store(1);
        redrawHost();
    }

    // ---- 错误模式绘制：红色标题 + 诊断文本 + 关闭按钮 ----
    void drawErrorMode(int X, int Y, int W, int H) {
        // 深色背景
        fl_color(fl_rgb_color(22, 24, 28));
        fl_rectf(X, Y, W, H);

        const int PAD = 40;
        const int LX  = X + PAD;
        const int LW  = W - PAD * 2;

        // 顶部红色条
        fl_color(fl_rgb_color(180, 50, 50));
        fl_rectf(X, Y, W, 4);

        // 标题
        draw_text(LX, Y + 28, LW, 36, "游戏启动失败", fl_rgb_color(240, 90, 90), 22);

        // 退出码
        char code[64];
        std::snprintf(code, sizeof(code), "进程退出码：%d", errCode_);
        draw_text(LX, Y + 74, LW, 28, code, fl_rgb_color(200, 200, 210), 14);

        // 详细信息标题
        draw_text(LX, Y + 112, LW, 24, "诊断信息（最近日志）", fl_rgb_color(160, 165, 175), 13);
        fl_color(fl_rgb_color(60, 64, 72));
        fl_line(LX, Y + 138, LX + LW, Y + 138);

        // 日志正文（可滚动）
        const int top = Y + 148;
        const int bot = Y + H - 80;
        fl_push_clip(LX, top, LW, bot - top);
        int yy = top - errScroll_;
        std::string txt = errDetail_;
        size_t pos = 0;
        while (pos <= txt.size()) {
            size_t nl = txt.find('\n', pos);
            std::string line = (nl == std::string::npos) ? txt.substr(pos) : txt.substr(pos, nl - pos);
            if (line.size() > 110) line = utf8_truncate(line, 108);
            if (yy >= top - 20 && yy < bot + 20)
                draw_text(LX, yy, LW, 20, line, fl_rgb_color(190, 195, 205), 11);
            yy += 19;
            if (nl == std::string::npos) break;
            pos = nl + 1;
        }
        fl_pop_clip();

        // 关闭按钮
        const int bw = 120, bh = 36;
        int bx = X + (W - bw) / 2, by = Y + H - 56;
        bool hot = hit(bx, by, bw, bh);
        fill_round_rect(bx, by, bw, bh, 8, hot ? clr_accent() : clr_accent2());
        draw_text_center(bx, by, bw, bh, "关闭", FL_WHITE, 14);
        lastBtnX_ = bx; lastBtnY_ = by;

        // 提示
        draw_text(LX, bot + 6, LW, 20, "滚动鼠标滚轮可查看更早的日志", fl_rgb_color(120, 126, 136), 10);
    }

    // ================================================================ 绘制
    void draw() override {
        static LONGLONG s_t0 = 0;
        static int s_frames = 0;
        LONGLONG t0 = GetTickCount64();
        if (!vis_) return;
        if (!cardValid_) set_bounds(x(), y(), w(), h());


        // 沉浸式铺满：直接用 x/y/w/h 作为整个内容区
        const int X = x(), Y = y(), W = w(), H = h();
        if (W < 10 || H < 10) return;

        // ★ 错误模式
        if (errMode_) { drawErrorMode(X, Y, W, H); return; }

        // ---------- 1. 渐变背景（用色带，每 8px 一条，避免逐行绘制卡顿）----------
        {
            const int BAND = 8;
            for (int yy = 0; yy < H; yy += BAND) {
                double t = (double)yy / (double)H;
                int r = (int)(30 + (10 - 30) * t);
                int g = (int)(32 + (11 - 32) * t);
                int b = (int)(38 + (14 - 38) * t);
                fl_color(fl_rgb_color((uchar)r, (uchar)g, (uchar)b));
                int hh = (yy + BAND > H) ? (H - yy) : BAND;
                fl_rectf(X, Y + yy, W, hh);
            }
        }

        // ---------- 2. 底部 200px 压暗（色带，不逐点绘制）----------
        {
            int gH = 200; if (gH > H) gH = H;
            const int BAND = 10;
            for (int i2 = 0; i2 < gH; i2 += BAND) {
                double a = (double)i2 / gH;
                int v = (int)(38 - 38 * a);
                fl_color(fl_rgb_color((uchar)v, (uchar)(v + 1), (uchar)(v + 4)));
                int hh = (i2 + BAND > gH) ? (gH - i2) : BAND;
                fl_rectf(X, Y + H - gH + i2, W, hh);
            }
        }

        // ---------- 3. 计算进度 ----------
        const long long cur = g_progCur.load();
        const long long tot = g_progTotal.load();
        int done = g_progStep.load();
        double ratio;
        if (done_.load())        ratio = 1.0;
        else if (tot > 0)        ratio = done / 4.0 + (double)cur / (double)tot * 0.25;
        else                     ratio = done / 4.0;
        if (ratio < 0) ratio = 0;
        if (ratio > 1) ratio = 1;

        // ---------- 4. 左下角：状态 + 阶段 ----------
        std::string st;
        if (dlMode_)            st = "正在下载 " + version_ + " …";
        else if (done >= 4)     st = version_.empty() ? "游戏已启动" : ("游戏已启动 · " + version_);
        else if (!version_.empty()) st = "正在启动  " + version_ + " …";
        else                    st = "正在启动 …";

        const int LX = X + 32;
        const int LW = W - 32 - 180;

        draw_text(LX, Y + H - 90, LW, 34, st, fl_rgb_color(228, 231, 236), 16);

        // 阶段名
        static const char* kStage[5] = {
            "检测 Java 版本", "处理游戏依赖", "创建游戏进程", "等待游戏窗口", "完成"
        };
        int si = (done >= 4) ? 4 : (done < 0 ? 0 : done);
        draw_text(LX, Y + H - 54, LW, 28, kStage[si], fl_rgb_color(138, 144, 156), 12);

        // 真实操作文字
        std::string op;
        { std::lock_guard<std::mutex> lk(g_opMtx); op = g_opText; }
        if (!op.empty() && done < 4)
            draw_text(LX, Y + H - 128, LW, 24, op, clr_accent2(), 11);

        // 百分比（右下）
        {
            char pc[16];
            std::snprintf(pc, sizeof(pc), "%d%%", (int)std::lround(ratio * 100.0));
            draw_text_right(X, Y + H - 90, W - 32, 34, pc, fl_rgb_color(228, 231, 236), 16);
        }

        // ---------- 5. 贴底进度条 ----------
        const int barH = 4;
        fl_color(fl_rgb_color(38, 40, 46));
        fl_rectf(X, Y + H - barH, W, barH);
        if (ratio > 0) {
            int fw = (int)(W * ratio);
            if (fw < 2) fw = 2;
            fl_color(clr_accent2());
            fl_rectf(X, Y + H - barH, fw, barH);
        }

        // ---------- 6. 取消按钮（右下角，进度条上方）----------
        int bx = 0, by = 0, bw = 0, bh = 0;
        button_rect(bx, by, bw, bh);
        by = Y + H - 60;
        bool hot = hit(bx, by, bw, bh);
        fill_round_rect(bx, by, bw, bh, 7,
                        (press_ == 2) ? clr_accent() : (hot ? clr_card_sel() : clr_card()));
        draw_text_center(bx, by, bw, bh, "取消", clr_text(), 13);
        lastBtnX_ = bx; lastBtnY_ = by;
    }

    // ================================================================ 事件
    int handle(int e) override {
        if (!vis_) return 0;

        // 用 draw() 记录的实际按钮位置
        int bx = lastBtnX_, by = lastBtnY_, bw = BTN_W, bh = BTN_H;
        if (bx == 0 && by == 0) { bx = x() + w() - 24 - BTN_W; by = y() + h() - 60; }
        const bool hot = hit(bx, by, bw, bh);

        switch (e) {
        case FL_ENTER:
        case FL_MOVE:
            if (hot && press_ == 0)       { press_ = 1; redrawHost(); }
            else if (!hot && press_ == 1) { press_ = 0; redrawHost(); }
            return 1;
        case FL_LEAVE:
            if (press_ == 1) { press_ = 0; redrawHost(); }
            return 1;
        case FL_PUSH:
            press_ = hot ? 2 : 0;
            redrawHost();
            return 1;
        case FL_RELEASE: {
            int was = press_;
            press_ = hot ? 1 : 0;
            redrawHost();
            if (was == 2 && hot) fire();
            return 1;
        }
        case FL_DRAG:
            return 1;                    // 进行中不响应窗口拖动
        case FL_SHORTCUT:
            if (Fl::event_key() == FL_Escape) {
                if (done_.load()) fire();
                return 1;
            }
            return 1;
        default:
            return 1;                    // 吞掉全部事件，避免穿透到底下的界面
        }
    }

    void resize(int X, int Y, int W, int H) override {
        Fl_Widget::resize(X, Y, W, H);
        if (vis_) fit_to(parent());
        else     set_bounds(X, Y, W, H);
    }

private:
    // ---------------------------------------------------------------- 数据
    struct Rect { int x = 0, y = 0, w = 0, h = 0; };

    Rect         card_;
    std::string  version_;
    Fl_Group*    host_    = nullptr;   // 浮层所在的组（父区域）
    OverlayRoot* root_    = nullptr;   // 半透明占位
    Fl_Window*   alphaHost_ = nullptr; // 被临时改回不透明的窗口
    int          savedAlpha_ = 0;
    bool         cardValid_  = false;
    int          press_      = 0;      // 0 普通 / 1 悬停 / 2 按下
    int          baseStep_   = 0;
    int          animOn_     = 0;
    int          hiding_     = 0;      // ★ hide() 重入保护（onClose 里再调 hide 会卡死）
    int          firing_     = 0;      // ★ fire() 重入保护
    int          frame_      = 0;      // 静态帧计数（UI 线程写）

    int lastBtnX_ = 0, lastBtnY_ = 0;   // 取消按钮实际位置（供 handle 命中）
    std::atomic<int> vis_{ 0 };
    std::atomic<int> done_{ 0 };
    std::atomic<int> stepDone_[4] = {};// 每步是否已完成

    static std::mutex& status_mtx() {
        static std::mutex m;
        return m;
    }

    // ---------------------------------------------------------------- 父区域
    void fit_to(Fl_Group* pg) {
        if (!pg || (Fl_Widget*)pg == (Fl_Widget*)this) return;
        // ★ 用父容器真实尺寸铺满内容区（顶栏 66px 保持可见）
        const int HDR = 66;
        int gx = 0, gy = HDR;
        int gw = pg->w();
        int gh = pg->h() - HDR;
        if (gw < 1)   gw = 1060;
        if (gh < 66)  gh = pg->h();   // 太矮就整窗铺（兜底）

        OverlayRoot* r = find_root(pg);
        if (!r) {
            r = new OverlayRoot(gx, gy);
            pg->insert(*r, pg->children() - 1);
        }
        r->position(gx, gy);
        r->size(gw, gh);
        r->show();

        root_ = r;
        host_ = pg;
        Fl_Widget::resize(gx, gy, gw, gh);
        set_bounds(gx, gy, gw, gh);
    }

    static OverlayRoot* find_root(Fl_Group* g) {
        if (!g) return nullptr;
        for (int i = 0; i < g->children(); ++i) {
            OverlayRoot* r = dynamic_cast<OverlayRoot*>(g->child(i));
            if (r) return r;
        }
        return nullptr;
    }

    void detach_root() {
        if (root_) {
            root_->hide();
            if (root_->parent()) root_->parent()->remove(*root_);
            root_ = nullptr;
        }
        host_ = nullptr;
    }

    // 中央卡片：560x200，父区域放不下时收缩
    // ★ 卡片铺满整个内容区（不留边距）
    void set_bounds(int X, int Y, int W, int H) {
        card_.x = X;
        card_.y = Y;
        card_.w = W;
        card_.h = H;
        cardValid_ = true;
    }

    void button_rect(int& bx, int& by, int& bw, int& bh) const {
        bw = BTN_W;
        bh = BTN_H;
        bx = card_.x + card_.w - 24 - bw;
        by = card_.y + card_.h - 35;
    }

    static bool hit(int bx, int by, int bw, int bh) {
        int ex = Fl::event_x(), ey = Fl::event_y();
        return ex >= bx && ex < bx + bw && ey >= by && ey < by + bh;
    }

    // ---------------------------------------------------------------- 透明窗口兜底
    // 浮层不能挂在一个半透明窗口里（整个窗口都会跟着淡下去），临时改回不透明。
    void suppress_transparent_host() {
        Fl_Group* pg = parent();
        Fl_Window* w = pg ? pg->window() : nullptr;
        if (!w || w == pg) return;
        // 没有 gui_alpha() 公接口时这里保持 0，窗口本来就该是不透明的。
        (void)w;
    }

    void clear_transparent_host() {
        (void)alphaHost_;
        (void)savedAlpha_;
        alphaHost_  = nullptr;
        savedAlpha_ = 0;
    }

    // ---------------------------------------------------------------- 绘制细节
    void draw_shadow() {
        for (int i = 6; i >= 1; --i)
            stroke_round_rect(card_.x - i, card_.y - i, card_.w + i * 2, card_.h + i * 2,
                              CARD_R + i, fl_rgb_color(16, 17, 20));
    }

    // 当前步骤前面的小圆圈：12 段圆环 + 中心点，靠 frame_ 旋转
    void draw_spinner(double cx, double cy, double r) {
        const int    SEG = 12;
        const double PI  = 3.14159265358979323846;
        int off = (frame_ / 3) % SEG;
        fl_line_style(FL_SOLID, 2);
        for (int i = 0; i < SEG; ++i) {
            int k = (i + off) % SEG;
            int v = 70 + k * 15;                 // 亮度随段递增 → 旋转感
            if (v > 232) v = 232;
            fl_color(fl_rgb_color((uchar)v, (uchar)v, (uchar)v));
            double a1 = -PI / 2 + i * (2 * PI / SEG);
            double a2 = a1 + (2 * PI / SEG) * 0.62;
            fl_line(cx + r * std::cos(a1), cy + r * std::sin(a1),
                    cx + r * std::cos(a2), cy + r * std::sin(a2));
        }
        fl_line_style(0, 0);
        fl_color(clr_text());
        fl_pie(cx - 2.0, cy - 2.0, 4.0, 4.0, 0.0, 360.0);
    }

    void draw_button(int bx, int by, int bw, int bh) {
        const bool fin = done_.load() != 0;
        Fl_Color bg;
        if (fin) {
            bg = (press_ == 1) ? clr_accent() : clr_accent2();
            if (press_ == 2) bg = clr_card_sel();
        } else {
            bg = (press_ == 1) ? fl_rgb_color(72, 77, 86) : fl_rgb_color(58, 62, 70);
            if (press_ == 2) bg = fl_rgb_color(48, 51, 57);
        }
        fill_round_rect(bx, by, bw, bh, 8, bg);
        fl_font(FL_HELVETICA, 14);
        fl_color(FL_WHITE);
        fl_draw(fin ? "关闭" : "取消", bx, by, bw, bh, FL_ALIGN_CENTER | FL_ALIGN_INSIDE);
    }

    // ---------------------------------------------------------------- 动画
    static int& frame_ref() { static int f = 0; return f; }

    void start_anim() {
        if (animOn_) return;
        animOn_ = 1;
        Fl::add_timeout(1.0 / 60.0, &Overlay::tick_cb, this);
    }

    void leave_all() {
        animOn_ = 0;
        Fl::remove_timeout(&Overlay::tick_cb, this);
    }

    static void tick_cb(void* u) {
        Overlay* o = static_cast<Overlay*>(u);
        if (!o || !o->vis_) { if (o) o->leave_all(); return; }
        int prev = o->frame_;
        o->frame_ = ++frame_ref();
        // ★ 浮层是铺满全屏的不透明自绘层，标脏自己就够。
        //   原来每帧 host_->redraw() 等于整窗重绘（全屏填充 + 6 个页面），
        //   是启动时界面「卡顿 / 假死」的主因之一。
        if (o->root_ || (prev / 3) != (o->frame_ / 3)) o->redraw();
        Fl::repeat_timeout(1.0 / 60.0, &Overlay::tick_cb, o);
    }

    // ---------------------------------------------------------------- 其它
    void redrawHost() {
        // 浮层不透明全屏自绘，不需要父窗口跟着重绘（父窗口重绘会整窗清屏）
        Fl_Widget::redraw();
    }

    static int clampStep(int s) { return s < 0 ? 0 : (s > 4 ? 4 : s); }

    // 点按钮：先 hide()（触发 onClose），再按状态调用 onCancel / onFinish
    void fire() {
        // ★ 防重入：fire 会在 hide() 之前/之后各触发一次回调链，
        //   期间任何回调再次点击/再次 hide 都会叠加，最终卡死主线程。
        if (firing_) return;
        firing_ = 1;

        if (errMode_) {               // 错误模式：关闭按钮
            errMode_ = false;
            press_ = 0;
            auto f = onFinish;
            hide();
            if (f) f();
            firing_ = 0;
            return;
        }
        const bool fin = done_.load() != 0;
        // ★ 取消：先把逻辑层的取消标志立起来（后台线程据此尽早返回），
        //   再收起浮层，顺序不能反 —— 之前先 hide 再置标志，浮层已经消失
        //   但后台线程还在跑，界面看似「卡住」。
        if (!fin) g_cancelLaunch = true;
        press_ = 0;
        auto cancel = onCancel;
        auto finish = onFinish;
        hide();
        if (fin) { if (finish) finish(); }
        else     { if (cancel) cancel(); }
        firing_ = 0;

        // ★ 立刻把界面刷出来：取消后没有再画浮层的机会，
        //   不主动 flush 窗口会保留浮层残影，看起来像「点了取消卡死」。
        if (Fl::first_window()) { Fl::first_window()->redraw(); Fl::flush(); }
    }
};


// ============================================================================
//  第七部分：逻辑层实现
// ============================================================================
//  core.cpp — ReignLaunch 逻辑层（从 Win32 版 ReignLaunch.cpp 抽取）
//  不含任何界面代码：下载 / 安装 / 启动 / 账户 / Java / 配置
// ============================================================================

// ============================ 全局定义 ============================
Config      g_cfg;
std::string g_dataDir;
std::string g_cfgPath;

std::vector<std::string> g_versions;
std::mutex              g_versionsMtx;   // ★ 保护 g_versions：后台 ScanVersions 会整体替换它
int         g_selVersion = -1;
Page        g_page = PAGE_LAUNCH;
std::atomic<bool> g_launching{ false };
std::atomic<bool> g_appClosing{ false };
std::atomic<bool> g_needScanVersions{ false };

std::atomic<int>  g_progState{ 0 };
std::atomic<int>  g_progCur{ 0 };
std::atomic<int>  g_progTotal{ 0 };
std::atomic<int>  g_stepCur{ 0 };
std::atomic<int>  g_progStep{ 0 };   // 当前步骤 0..3（用于进度条映射）

// ---------- 游戏异常退出信息（UI 弹窗用）----------
std::atomic<bool>  g_gameCrashed{ false };    // 游戏异常退出
std::atomic<int>   g_gameExitCode{ 0 };      // 退出码
std::mutex         g_crashMtx;
std::string        g_crashDetail;            // 诊断信息（日志尾部）
std::mutex        g_opMtx;
std::string       g_opText;               // 正在执行的操作（真实文字）
std::atomic<bool> g_cancelLaunch{ false };

DWORD        g_overlayDoneTick = 0;
std::wstring g_status;
std::mutex   g_statusMtx;
// ★ g_status 会被后台线程（下载 / 登录 / 启动）写，同时 UI 线程在 draw() 里读。
//   裸 std::wstring 的并发读写会让读到的长度和缓冲区对不上（std::length_error）。
void SetStatus(const std::wstring& s) {
    std::lock_guard<std::mutex> lk(g_statusMtx);
    g_status = s;          // ★ 必须是赋值，不能调 SetStatus（否则无限递归爆栈）
}
std::wstring GetStatus() {
    std::lock_guard<std::mutex> lk(g_statusMtx);
    return g_status;
}
HWND         g_hwnd = nullptr;
std::atomic<bool> g_gameShown{ false };
std::atomic<bool> g_scanWorker{ false };
std::atomic<bool> g_dirCandWorker{ false };
std::atomic<bool> g_javaCandWorker{ false };

static std::mutex              g_logMutex;

// ---------------- 前置声明（定义在文件后面）----------------
bool FileExists(const fs::path& p);
bool DirExists(const fs::path& p);
std::string JavaVersionOf(const fs::path& javaw);
int RequiredJavaMajor(const std::string& id);
std::string PickJavaFor(int need);
json ResolveVersion(const std::string& id, int depth);
bool RulesAllow(const json& rules);
bool HttpRequest(const std::string& urlU8, const std::string& method,
                        const std::string& body, const std::string& contentType,
                        std::vector<unsigned char>& out, std::string& err,
                        const std::function<void(long long got, long long total)>& onProgress);
inline bool HttpRequest(const std::string& u, const std::string& m,
                         const std::string& b, const std::string& c,
                         std::vector<unsigned char>& o, std::string& e) {
    return HttpRequest(u, m, b, c, o, e, nullptr);
}
std::string ToMirror(std::string url);
bool DownloadFile(const std::string& url, const fs::path& dest, std::string& err,
                  TaskGroup group);
inline bool DownloadFile(const std::string& u, const fs::path& d, std::string& e) {
    return DownloadFile(u, d, e, (TaskGroup)-1);
}
std::string Sha1Hex(const std::vector<unsigned char>& data);
bool BuildLaunchPlan(const std::string& versionId, LaunchPlan& plan, std::string& error);
void DownloadMissing(const std::string& versionId, DownloadStats& st);
int CountMissing(const std::string& versionId);
bool InstallJava(int need);
static void PumpOutput(HANDLE hRead);
static bool WaitForGameWindow(DWORD pid, int timeoutMs);


bool ShouldIsolate(const std::string& id, const fs::path& mcDir);
fs::path InstanceModsDir();
std::string CurrentMcVersion();
std::string CurrentLoaderTag();
void RefreshInstalledMods();
void ScanVersions();
void SaveConfig();
void LoadConfig();
std::wstring U8ToW(const std::string& s);
std::string WToU8(const std::wstring& w);
std::string ExtractEmbeddedAuthlib();
std::string DetectAuthlib();
std::string OfflineUUID(const std::string& name);
void Log(const std::string& s);
void InstallModrinthModThread(std::string slug, std::string mcVer, std::string loaderTag, std::string targetVer, std::string wantVer = "");

// 等游戏窗口
struct WinWaitCtx { DWORD pid; bool found; };

// 微软登录状态（UI 读取并显示）
static std::wstring     g_msCode;
static std::wstring     g_msUrl;
static std::atomic<int> g_msState{ 0 };   // 0空闲 1进行中 2等待用户 3成功 4失败
static std::atomic<bool> g_msCancel{ false };
static std::wstring     g_msMsg;

// GDI+ 状态
static ULONG_PTR g_gpToken = 0;
static bool      g_gpOk = false;

// 自动更新状态
#define APP_TAG     L"v1.0.0"      // 用于更新检查比对（GitHub tag）
#define APP_VER_STR "1.0.0"       // 界面显示用
static std::wstring        g_newTag;
static std::string         g_newUrl;
static std::string         g_updaterUrl;   // Updater.exe 的下载地址（从 Release 资产取）
static std::atomic<int>    g_updateState{ 0 };
class Overlay;
extern Overlay* g_overlay;   // 定义在 4540 行附近
static std::atomic<bool>   g_updating{ false };
static bool g_updatePending = false;   // 更新已下载，关闭窗口后替换





// 前置声明
void RefreshJavaCands();
static void RebuildDlView();

// 模组搜索框由 UI 层提供，core 里用弱引用读取
static HWND g_hEdSearch = nullptr;

#define WM_APP_LOGIN (WM_APP + 13)

// 皮肤位图（UI 使用）
static HBITMAP g_skinBmp = nullptr;
static void LoadSkinBitmap() { /* FLTK 版不用 HBITMAP，空实现 */ }



std::vector<McVer> g_mcVers;
std::mutex g_mcVersMutex;   // 保护 g_mcVers（工作线程写、UI 线程读）
std::atomic<int>   g_mcVersState{ 0 };
std::atomic<int>          g_mcVersProg{ 0 };   // 版本清单拉取进度 0~100
int                       g_mcVersProgShown = 0;   // 平滑显示用（UI 线程独占）
std::atomic<int>          g_modProg{ 0 };      // 模组列表拉取进度 0~100
int                g_dlFilter = 0;
std::vector<int>   g_dlView;
int                g_dlSel = -1;
bool               g_dlDetail = false;
std::string        g_dlDetailMc;

std::atomic<int>   g_ldState[4] = { {0}, {0}, {0}, {0} };
std::wstring       g_ldVer[4];
int                g_dlLoader = 0;
std::vector<std::string> g_ldVers;
std::vector<std::string> g_ldFiles;
int                g_ldSel = -1;
std::atomic<int>   g_ldVersState{ 0 };
std::atomic<int>   g_ldGen{ 0 };

std::atomic<bool>  g_dlBusy{ false };
std::atomic<bool>  g_dlCancel{ false };
std::atomic<int>   g_userMode{ 0 };   // 登录页模式：0外置 1离线 2微软

std::vector<ModHit>      g_modHits;
std::mutex                 g_modHitsMutex;
std::vector<std::string> g_modFiles;
bool               g_modDetail = false;
std::string        g_modDetailSlug, g_modDetailTitle, g_modDetailDesc;
// 模组文件：URL 和文件名分开存，避免用换行符拼接
struct ModDep { std::string projectId; std::string name; };
struct ModFile { std::string url; std::string name; std::string gver; std::string loader; bool recommended = false; std::vector<ModDep> requiredDeps; };

std::vector<std::string> g_modVerNames;
std::vector<ModFile>     g_modVerFiles;
std::mutex               g_modVerMutex;   // 保护上面两个 vector（后台线程写）
std::atomic<int>   g_modVerState{ 0 };
std::atomic<int>   g_modVerGen{ 0 };
int                g_modVerSel = -1;
std::atomic<int>   g_modState{ 0 };
std::atomic<int>   g_modGen{ 0 };
int                g_modRunGen = 0;
std::atomic<bool>  g_cfFallback{ false };
int                g_modSel = -1;
int                g_modFileSel = -1;
int                g_modTab = 0;
int                g_modSource = 0;
int                g_modCat = 0;
int                g_dlSection = 0;
int                g_instTab = 0;

std::vector<Cand>  g_dirCands, g_javaCands;

std::atomic<long long> g_dlBytes{ 0 };
std::wstring           g_dlTarget;
long long              g_dlLastBytes = 0;
DWORD                  g_dlLastTick = 0;
double                 g_dlSpeed = 0;

HANDLE             g_gameProc = nullptr;
std::atomic<DWORD> g_gamePid{ 0 };
std::mutex         g_gameProcMtx;

void GameProcClose() {
    std::lock_guard<std::mutex> lk(g_gameProcMtx);
    if (g_gameProc) { CloseHandle(g_gameProc); g_gameProc = nullptr; }
}

int g_listScroll = 0;
std::atomic<int> g_loginState{ 0 };




// ---------------- U8ToW ----------------
std::wstring U8ToW(const std::string& s) {
    if (s.empty()) return L"";
    int n = MultiByteToWideChar(CP_UTF8, 0, s.c_str(), (int)s.size(), nullptr, 0);
    std::wstring w(n, L'\0');
    MultiByteToWideChar(CP_UTF8, 0, s.c_str(), (int)s.size(), &w[0], n);
    return w;
}

// ---------------- WToU8 ----------------
std::string WToU8(const std::wstring& w) {
    if (w.empty()) return "";
    int n = WideCharToMultiByte(CP_UTF8, 0, w.c_str(), (int)w.size(), nullptr, 0, nullptr, nullptr);
    std::string s(n, '\0');
    WideCharToMultiByte(CP_UTF8, 0, w.c_str(), (int)w.size(), &s[0], n, nullptr, nullptr);
    return s;
}

// ---------------- EndsWithNoCase ----------------
static bool EndsWithNoCase(const std::string& s, const std::string& suffix) {
    if (s.size() < suffix.size()) return false;
    return _stricmp(s.c_str() + s.size() - suffix.size(), suffix.c_str()) == 0;
}

// ---------------- EffectiveJavaExe ----------------
static std::string EffectiveJavaExe() {
    // 统一使用 java.exe（不是 javaw.exe）
    // 配合 CreateProcess 的 CREATE_NO_WINDOW，控制台不会出现黑窗口
    std::string p = g_cfg.javaPath;
    if (EndsWithNoCase(p, "javaw.exe")) {
        std::string cand = p.substr(0, p.size() - 9) + "java.exe";
        if (FileExists(fs::u8path(cand))) return cand;
    }
    if (EndsWithNoCase(p, "java.exe")) return p;
    return p;
}

// ---------------- TrimSlash ----------------
std::string TrimSlash(std::string s) {
    while (!s.empty() && (s.back() == '/' || s.back() == '\\')) s.pop_back();
    return s;
}

// ---------------- FileExists ----------------
bool FileExists(const fs::path& p) {
    std::error_code ec; return fs::exists(p, ec) && !fs::is_directory(p, ec);
}

// ---------------- DirExists ----------------
bool DirExists(const fs::path& p) {
    std::error_code ec; return fs::is_directory(p, ec);
}

// ---------------- ExeDir ----------------
static fs::path ExeDir() {
    wchar_t buf[MAX_PATH];
    GetModuleFileNameW(nullptr, buf, MAX_PATH);
    return fs::path(buf).parent_path();
}

// ---------------- ExtractEmbeddedAuthlib ----------------
std::string ExtractEmbeddedAuthlib() {
    HRSRC hr = FindResourceA(nullptr, MAKEINTRESOURCEA(IDR_AUTHLIB), MAKEINTRESOURCEA(10));
    if (!hr) return "";
    DWORD sz = SizeofResource(nullptr, hr);
    HGLOBAL hg = LoadResource(nullptr, hr);
    if (!hg || sz == 0) return "";
    const void* src = LockResource(hg);
    if (!src) return "";

    std::vector<fs::path> targets;
    if (!g_dataDir.empty()) targets.push_back(fs::u8path(g_dataDir) / L"authlib-injector.jar");
    targets.push_back(ExeDir() / L"authlib-injector.jar");

    for (auto& dst : targets) {
        std::error_code ec;
        if (FileExists(dst) && fs::file_size(dst, ec) == sz) return WToU8(dst.wstring());

        fs::create_directories(dst.parent_path(), ec);
        {
            std::ofstream f{ dst, std::ios::binary | std::ios::trunc };
            if (!f) continue;
            f.write((const char*)src, (std::streamsize)sz);
            f.close();
        }
        if (FileExists(dst) && fs::file_size(dst, ec) == sz) return WToU8(dst.wstring());
    }
    return "";
}

// ---------------- Log ----------------
// ★ 异步落盘：原来每次 Log() 都同步 open/write/close 一次日志文件。
//   游戏输出线程会高频调用，磁盘一忙整窗跟着卡。
static std::mutex              g_logQmtx;
static std::deque<std::string> g_logQueue;
static std::atomic<bool>       g_logWorker{ false };
static std::mutex              g_logFileMtx;
static std::vector<std::string> g_logs;

static void LogFileWrite(const std::string& text) {
    if (g_dataDir.empty() || text.empty()) return;
    std::lock_guard<std::mutex> lk(g_logFileMtx);
    FILE* f = nullptr;
    std::string path = g_dataDir + "\\launcher.log";
    if (fopen_s(&f, path.c_str(), "ab") != 0 || !f) return;
    fwrite(text.data(), 1, text.size(), f);
    fclose(f);
}

static void LogWorkerLoop() {
    for (;;) {
        std::string batch;
        {
            std::lock_guard<std::mutex> lk(g_logQmtx);
            if (g_logQueue.empty()) { g_logWorker = false; return; }
            size_t n = 0;
            while (!g_logQueue.empty() && n < 256) {
                batch += g_logQueue.front();
                batch += "\r\n";
                g_logQueue.pop_front();
                ++n;
            }
        }
        LogFileWrite(batch);
        std::this_thread::sleep_for(std::chrono::milliseconds(20));
    }
}

void Log(const std::string& s) {    SYSTEMTIME st; GetLocalTime(&st);
    char ts[24] = {0};
    snprintf(ts, sizeof(ts), "%02d:%02d:%02d ", st.wHour, st.wMinute, st.wSecond);

    {
        std::lock_guard<std::mutex> lk(g_logMutex);
        g_logs.push_back(s);
        if (g_logs.size() > 5000) g_logs.erase(g_logs.begin(), g_logs.begin() + 1000);
    }
    {
        std::lock_guard<std::mutex> lk(g_logQmtx);
        if (g_logQueue.size() < 20000) g_logQueue.push_back(std::string(ts) + s);
    }
    if (!g_logWorker.exchange(true)) {
        std::thread([]() { LogWorkerLoop(); }).detach();
    }
}

// ---------------- 崩溃诊断 ----------------
// 未捕获的 C++ 异常（如 std::string(nullptr)）会调用 std::terminate，
// 默认直接静默退出，什么线索都不留。这里接管 terminate 和 SEH，
// 把异常类型/消息/调用栈写进日志，下次崩溃就有据可查。
#include <exception>
#include <typeinfo>
#include <dbghelp.h>

static void WriteCrashLog(const std::string& msg) {
    // 崩溃路径不能用普通 Log()（可能正在崩溃中，锁不可靠），直接追加写文件
    std::string path = g_dataDir + "/crash.log";
    FILE* f = nullptr;
    if (fopen_s(&f, path.c_str(), "ab") == 0 && f) {
        SYSTEMTIME st; GetLocalTime(&st);
        char ts[32] = {0};
        snprintf(ts, sizeof(ts), "[%04d-%02d-%02d %02d:%02d:%02d] ",
                 st.wYear, st.wMonth, st.wDay, st.wHour, st.wMinute, st.wSecond);
        fwrite(ts, 1, strlen(ts), f);
        fwrite(msg.data(), 1, msg.size(), f);
        fwrite("\n", 1, 1, f);
        fclose(f);
    }
}

// 把崩溃地址翻译成「模块名+偏移」，这样日志里能直接看出崩在哪个 DLL
static std::string DescribeAddr(void* p);

// 把当前调用栈符号化，写入崩溃日志（地址 + 模块+偏移）
static void WriteCrashStack(void* const* frames, int n) {
    std::string out = "  stack:\n";
    for (int i = 0; i < n; ++i) {
        char line[560];
        DWORD64 addr = (DWORD64)(uintptr_t)frames[i];
        snprintf(line, sizeof(line), "    #%d 0x%016llX %s\n", i,
                 (unsigned long long)addr, DescribeAddr(frames[i]).c_str());
        out += line;
    }
    WriteCrashLog(out);
}

static void TerminateHandler() {
    std::string msg = "std::terminate 被调用";
    try {
        std::exception_ptr ep = std::current_exception();
        if (ep) {
            try { std::rethrow_exception(ep); }
            catch (const std::exception& e) {
                msg += " | what(): ";
                msg += e.what() ? e.what() : "(null)";
            }
            catch (...) { msg += " | 非 std::exception 异常"; }
        } else {
            msg += " | 没有活跃异常（通常是 terminate 被显式调用）";
        }
    } catch (...) {}
    WriteCrashLog(msg);

    // 尝试抓调用栈（CaptureStackBackTrace 不需要符号服务）
    void* frames[24];
    int n = (int)CaptureStackBackTrace(0, 24, frames, nullptr);
    WriteCrashStack(frames, n);

    // 写完日志后立刻退出（避免再跑到别的崩溃点）
    ExitProcess(3);
}

// 把崩溃地址翻译成「模块名+偏移」，这样日志里能直接看出崩在哪个 DLL
static std::string DescribeAddr(void* p) {
    HMODULE hmod = nullptr;
    if (GetModuleHandleExA(GET_MODULE_HANDLE_EX_FLAG_FROM_ADDRESS |
                           GET_MODULE_HANDLE_EX_FLAG_UNCHANGED_REFCOUNT,
                           (LPCSTR)p, &hmod) && hmod) {
        char path[MAX_PATH] = {0};
        GetModuleFileNameA(hmod, path, MAX_PATH);
        const char* base = strrchr(path, '\\');
        base = base ? base + 1 : path;
        char buf[512];
        snprintf(buf, sizeof(buf), "%s+0x%llX", base,
                 (unsigned long long)((uintptr_t)p - (uintptr_t)hmod));
        return buf;
    }
    char buf[64];
    snprintf(buf, sizeof(buf), "%016llX", (unsigned long long)(uintptr_t)p);
    return buf;
}

static LONG WINAPI UnhandledFilter(PEXCEPTION_POINTERS ep) {
    if (ep && ep->ExceptionRecord) {
        char buf[512];
        snprintf(buf, sizeof(buf),
                 "SEH 异常 code=0x%08X addr=%016llX (%s)",
                 (unsigned)ep->ExceptionRecord->ExceptionCode,
                 (unsigned long long)(uintptr_t)ep->ExceptionRecord->ExceptionAddress,
                 DescribeAddr(ep->ExceptionRecord->ExceptionAddress).c_str());
        WriteCrashLog(buf);
        // ★ 把异常发生时的调用栈也写进 crash.log（只写模块+偏移，不需要符号）
        void* frames[32];
        int n = 0;
        frames[n++] = (void*)(uintptr_t)ep->ExceptionRecord->ExceptionAddress;
        n += (int)CaptureStackBackTrace(0, 31, frames + n, nullptr);
        if (n > 0) WriteCrashStack(frames, n);
    }
    return EXCEPTION_EXECUTE_HANDLER;
}

static void installCrashHandlers() {
    std::set_terminate(TerminateHandler);
    SetUnhandledExceptionFilter(UnhandledFilter);
}

// 退出前把队列里剩下的日志写完（最多等 500ms）
static void LogFlush() {
    for (int i = 0; i < 50; ++i) {
        bool empty;
        { std::lock_guard<std::mutex> lk(g_logQmtx); empty = g_logQueue.empty(); }
        if (empty) break;
        std::this_thread::sleep_for(std::chrono::milliseconds(10));
    }
}

// ---------------- LogTail ----------------
std::string LogTail(int n = 400) {
    std::lock_guard<std::mutex> lk(g_logMutex);
    int start = (int)g_logs.size() > n ? (int)g_logs.size() - n : 0;
    std::string out;
    for (int i = start; i < (int)g_logs.size(); ++i) { out += g_logs[i]; out += "\r\n"; }
    return out;
}

// ---------------- SaveConfig ----------------
// ★ 写盘串行化：退出时窗口回调、后台登录线程、设置页都会同时调 SaveConfig，
//   两个线程同时 rename 同一个 .tmp 会互相覆盖甚至失败。
static std::mutex g_cfgWriteMtx;

void SaveConfig() {
    std::lock_guard<std::mutex> wlk(g_cfgWriteMtx);
    json j;
    j["gameDir"]       = g_cfg.gameDir;
    j["isoMode"] = g_cfg.isoMode;
    j["dlThreads"] = g_cfg.dlThreads;
    j["extraJvm"] = g_cfg.extraJvm;
    j["extraGame"] = g_cfg.extraGame;
    j["dlSource"] = g_cfg.dlSource;
    j["cfProxy"]  = g_cfg.cfProxy;
    j["cfApiKey"] = g_cfg.cfApiKey;
    j["msClientId"] = g_cfg.msClientId;
    j["winMode"] = g_cfg.winMode;
    j["skinPath"] = g_cfg.skinPath;
    {
        json arr = json::array();
        for (auto& a : g_cfg.accounts) {
            json o;
            o["type"]   = a.type;
            o["name"]   = a.name;
            o["server"] = a.server;
            o["token"]  = a.token;
            o["uuid"]   = a.uuid;
            o["skin"]   = a.skin;
            o["refresh"] = a.refresh;
            o["clientToken"] = a.clientToken;
            arr.push_back(o);
        }
        j["accounts"] = arr;
        j["activeAcc"] = g_cfg.activeAcc;
    }
    j["javaPath"]      = g_cfg.javaPath;
    j["maxMemMB"]      = g_cfg.maxMemMB;
    j["playerName"]    = g_cfg.playerName;
    j["authType"]      = g_cfg.authType;
    j["authServer"]    = g_cfg.authServer;
    j["authToken"]     = g_cfg.authToken;
    j["authClientToken"]= g_cfg.authClientToken;
    j["authName"]      = g_cfg.authName;
    j["authUuid"]      = g_cfg.authUuid;
    j["authlibPath"]   = g_cfg.authlibPath;

    // ★ 原子写盘：先写 .tmp 再替换，避免写到一半被杀留下半个 JSON
    //   （下次启动配置全丢，账号也一起没了）。
    std::string text = j.dump(2);
    fs::path cfgPath = fs::u8path(g_cfgPath);
    std::error_code ec;
    fs::create_directories(cfgPath.parent_path(), ec);
    fs::path tmpPath = cfgPath;
    tmpPath += L".tmp";
    {
        FILE* fp = nullptr;
        if (fopen_s(&fp, WToU8(tmpPath.wstring()).c_str(), "wb") != 0 || !fp) return;
        fwrite(text.data(), 1, text.size(), fp);
        fflush(fp);
        fclose(fp);
    }
    fs::rename(tmpPath, cfgPath, ec);
    if (ec) {
        std::error_code e2;
        fs::remove(tmpPath, e2);
        FILE* fp = nullptr;
        if (fopen_s(&fp, g_cfgPath.c_str(), "wb") == 0 && fp) {
            fwrite(text.data(), 1, text.size(), fp);
            fclose(fp);
        }
    }
}

// ---------------- LoadConfig ----------------
void LoadConfig() {
    std::ifstream f{ fs::u8path(g_cfgPath) };
    if (!f) return;
    try {
        json j; f >> j;
        g_cfg.gameDir        = j.value("gameDir", std::string());
    g_cfg.isoMode = j.value("isoMode", 0);
    g_cfg.dlThreads = j.value("dlThreads", 16);
    g_cfg.extraJvm = j.value("extraJvm", std::string());
    g_cfg.extraGame = j.value("extraGame", std::string());
    g_cfg.dlSource = j.value("dlSource", 0);
    g_cfg.cfProxy  = j.value("cfProxy",  std::string());
    // 配置里没写就用内置 Key（结构体默认值已带）
    {
        std::string k = j.value("cfApiKey", std::string());
        if (!k.empty()) g_cfg.cfApiKey = k;
        else g_cfg.cfApiKey = CfApiKeyDecrypt();   // 用加密串解密
    }
    g_cfg.msClientId = j.value("msClientId", std::string("00000000402b5328"));
    g_cfg.winMode = j.value("winMode", 0);
    if (!j.contains("winMode") && j.contains("fullscreen"))   // 兼容旧的布尔配置
        g_cfg.winMode = j.value("fullscreen", false) ? 2 : 0;
    if (g_cfg.winMode < 0 || g_cfg.winMode > 2) g_cfg.winMode = 0;
    g_cfg.skinPath = j.value("skinPath", std::string());

    g_cfg.activeAcc = j.value("activeAcc", -1);
    if (j.contains("accounts") && j["accounts"].is_array()) {
        for (auto& o : j["accounts"]) {
            Account a;
            a.type   = o.value("type", std::string("offline"));
            a.name   = o.value("name", std::string());
            a.server = o.value("server", std::string());
            a.token  = o.value("token", std::string());
            a.uuid   = o.value("uuid", std::string());
            a.skin   = o.value("skin", std::string());
            a.refresh = o.value("refresh", std::string());
                a.clientToken = o.value("clientToken", std::string());
            if (!a.name.empty()) g_cfg.accounts.push_back(a);
        }
    }

    // 兼容上一版布尔配置
    if (j.contains("versionIsolation"))
        g_cfg.isoMode = j.value("versionIsolation", true) ? 0 : 2;
    g_cfg.javaPath       = j.value("javaPath", std::string());
    g_cfg.maxMemMB       = j.value("maxMemMB", 4096);
    g_cfg.playerName     = j.value("playerName", std::string("Steve"));
    // ★ auth 镜像字段必须先读！下面「accounts 为空时迁移单账号」要用到它，
    //   原来放在迁移之后，导致迁移出来的账号类型/名字/token 全是默认值，
    //   结果用户页列表和启动页显示的账号对不上
    g_cfg.authType       = j.value("authType", std::string("offline"));
    g_cfg.authServer     = j.value("authServer", std::string());
    g_cfg.authToken      = j.value("authToken", std::string());
    g_cfg.authClientToken= j.value("authClientToken", std::string());
    g_cfg.authName       = j.value("authName", std::string());
    g_cfg.authUuid       = j.value("authUuid", std::string());
    g_cfg.authlibPath    = j.value("authlibPath", std::string());

    // 账户列表为空则用当前单账号迁移（此时 auth* 与 playerName 都已就绪）
    if (g_cfg.accounts.empty()) {
        std::string nm = (g_cfg.authType == "thirdparty" || g_cfg.authType == "microsoft")
                         ? g_cfg.authName : g_cfg.playerName;
        if (nm.empty()) nm = g_cfg.authName;
        if (!nm.empty()) {
            Account a;
            a.type = g_cfg.authType.empty() ? "offline" : g_cfg.authType;
            a.name = nm;
            a.server = g_cfg.authServer;
            a.token = g_cfg.authToken;
            a.uuid = g_cfg.authUuid;
            a.skin = g_cfg.skinPath;
            a.clientToken = g_cfg.authClientToken;
            g_cfg.accounts.push_back(a);
            g_cfg.activeAcc = 0;
        }
    }
    // ★ 兜底：activeAcc 指向的账号必须和 auth* 一致，否则启动页和用户页会各说各话
    if (g_cfg.activeAcc < 0 || g_cfg.activeAcc >= (int)g_cfg.accounts.size()) {
        g_cfg.activeAcc = g_cfg.accounts.empty() ? -1 : 0;
    }
    if (g_cfg.activeAcc >= 0 && !g_cfg.authName.empty()) {
        const Account& a = g_cfg.accounts[g_cfg.activeAcc];
        if (a.name != g_cfg.authName) {
            // 优先找名字匹配的那条；找不到就把当前 auth* 同步进列表条目
            int found = -1;
            for (int i = 0; i < (int)g_cfg.accounts.size(); ++i)
                if (g_cfg.accounts[i].name == g_cfg.authName) { found = i; break; }
            if (found >= 0) {
                g_cfg.activeAcc = found;
            } else {
                Account& cur = g_cfg.accounts[g_cfg.activeAcc];
                cur.type   = g_cfg.authType;
                cur.name   = g_cfg.authName;
                cur.server = g_cfg.authServer;
                cur.token  = g_cfg.authToken;
                cur.uuid   = g_cfg.authUuid;
                cur.clientToken = g_cfg.authClientToken;
            }
        }
    }
    } catch (...) {}
}

// ---------------- DetectJava ----------------
std::string DetectJava() {
    std::vector<fs::path> cands;
    wchar_t buf[32767];
    if (GetEnvironmentVariableW(L"JAVA_HOME", buf, 32767))
        cands.push_back(fs::path(buf) / L"bin" / L"javaw.exe");

    wchar_t appdata[MAX_PATH];
    if (SUCCEEDED(SHGetFolderPathW(nullptr, CSIDL_APPDATA, nullptr, 0, appdata))) {
        fs::path hmcl = fs::path(appdata) / L".hmcl" / L"java" / L"windows-x86_64";
        std::error_code ec;
        if (DirExists(hmcl)) {
            for (auto& e : fs::directory_iterator(hmcl, ec)) {
                if (ec) break;
                cands.push_back(e.path() / L"bin" / L"javaw.exe");
            }
        }
    }
    cands.push_back(L"C:/Program Files/Java/jdk-17/bin/javaw.exe");
    cands.push_back(L"C:/Program Files/Java/jdk-21/bin/javaw.exe");

    for (auto& c : cands) if (FileExists(c)) return WToU8(c.wstring());
    return "";
}

// ---------------- DetectGameDir ----------------
std::string DetectGameDir() {
    std::vector<fs::path> cands;
    wchar_t appdata[MAX_PATH], profile[MAX_PATH];
    if (SUCCEEDED(SHGetFolderPathW(nullptr, CSIDL_APPDATA, nullptr, 0, appdata)))
        cands.push_back(fs::path(appdata) / L".minecraft");
    if (SUCCEEDED(SHGetFolderPathW(nullptr, CSIDL_PROFILE, nullptr, 0, profile)))
        cands.push_back(fs::path(profile) / L".minecraft");
    cands.push_back(L"D:/MC/.minecraft");
    cands.push_back(L"C:/MC/.minecraft");
    cands.push_back(L"D:/.minecraft");

    for (auto& c : cands) {
        std::error_code ec;
        if (fs::is_directory(c / L"versions", ec)) return WToU8(c.wstring());
    }
    return "";
}

// ---------------- DetectAuthlib ----------------
std::string DetectAuthlib() {
    std::vector<fs::path> cands;
    cands.push_back(ExeDir() / L"authlib-injector.jar");
    if (!g_cfg.gameDir.empty()) {
        fs::path g = GameDirPath();
        cands.push_back(g / L"authlib-injector.jar");
        cands.push_back(g.parent_path() / L"authlib-injector.jar");
    }
    // 任意 authlib-injector-*.jar
    for (auto& c : cands) if (FileExists(c)) return WToU8(c.wstring());

    std::error_code ec;
    for (auto& d : { ExeDir(), g_cfg.gameDir.empty() ? fs::path() : GameDirPath() }) {
        if (d.empty()) continue;
        for (auto& e : fs::directory_iterator(d, ec)) {
            if (ec) break;
            std::string n = WToU8(e.path().filename().wstring());
            if (n.rfind("authlib-injector", 0) == 0 && e.path().extension() == L".jar")
                return WToU8(e.path().wstring());
        }
    }
    return "";
}

// ---------------- ScanVersions ----------------
// ★ 后台线程执行：只原地更新 g_versions / g_selVersion。
//   原来开头就 g_versions.clear()，UI 在扫描期间会读到空列表；
//   而且每次扫描都把选中项重置成第一个实例。
void ScanVersions() {
    std::vector<std::string> found;
    std::string curSel;
    {
        std::lock_guard<std::mutex> lk(g_versionsMtx);
        if (g_selVersion >= 0 && g_selVersion < (int)g_versions.size())
            curSel = g_versions[g_selVersion];
    }

    if (!g_cfg.gameDir.empty()) {
        fs::path verDir = GameDirPath() / L"versions";
        std::error_code ec;
        if (DirExists(verDir)) {
            for (auto& e : fs::directory_iterator(verDir, ec)) {
                if (ec) break;
                std::error_code ed;
                if (!e.is_directory(ed)) continue;
                std::string id = WToU8(e.path().filename().wstring());
                if (FileExists(e.path() / fs::u8path(id + ".json")))
                    found.push_back(id);
            }
        }
    }
    std::sort(found.begin(), found.end(), std::greater<std::string>());

    {
        std::lock_guard<std::mutex> lk(g_versionsMtx);
        g_versions = std::move(found);
    }
    { std::lock_guard<std::mutex> lk(g_versionsMtx);
      if (g_versions.empty()) {
        g_selVersion = -1;
      } else {
        int keep = -1;
        if (!curSel.empty())
            for (int i = 0; i < (int)g_versions.size(); ++i)
                if (g_versions[i] == curSel) { keep = i; break; }
        g_selVersion = (keep >= 0) ? keep : 0;
      }
    }
    // 不清 g_listScroll：后台扫描会周期性触发，清零会让列表自己跳回顶部
}

// ---------------- ReadJsonFile ----------------
json ReadJsonFile(const fs::path& p) {
    std::ifstream f(p);
    if (!f) return json();
    try { json j; f >> j; return j; } catch (...) { return json(); }
}

// ---------------- ResolveVersion ----------------
json ResolveVersion(const std::string& id, int depth) {
    if (depth > 6) return json();
    fs::path base = GameDirPath() / L"versions" / fs::u8path(id);
    json child = ReadJsonFile(base / fs::u8path(id + ".json"));
    if (!child.is_object()) return json();

    std::string parentId = child.value("inheritsFrom", std::string());
    if (parentId.empty()) return child;

    json parent = ResolveVersion(parentId, depth + 1);
    if (!parent.is_object()) return child;

    json merged = parent;
    for (auto it = child.begin(); it != child.end(); ++it) {
        const std::string& k = it.key();
        if (k == "libraries" && merged.contains("libraries") && merged["libraries"].is_array()) {
            for (auto& lib : it.value()) merged["libraries"].push_back(lib);
        } else if (k == "arguments" && merged.contains("arguments")) {
            for (auto& sub : it.value().items()) {
                const std::string& sk = sub.key();
                if (merged["arguments"].contains(sk) && merged["arguments"][sk].is_array())
                    for (auto& v : sub.value()) merged["arguments"][sk].push_back(v);
                else
                    merged["arguments"][sk] = sub.value();
            }
        } else {
            merged[k] = it.value();
        }
    }
    return merged;
}

// ---------------- RulesAllow ----------------
bool RulesAllow(const json& rules) {
    if (!rules.is_array() || rules.empty()) return true;

    bool hasAllow = false;
    for (auto& r : rules)
        if (r.is_object() && r.value("action", std::string()) == "allow") { hasAllow = true; break; }

    bool matched = false;
    for (auto& r : rules) {
        if (!r.is_object()) continue;
        std::string action = r.value("action", "");
        bool ok = true;
        if (r.contains("os") && r["os"].is_object()) {
            const json& os = r["os"];
            if (os.contains("name") && os["name"].get<std::string>() != "windows") ok = false;
            if (ok && os.contains("arch")) {
                std::string a = os["arch"].get<std::string>();
                if (a != "x86_64" && a != "amd64") ok = false;
            }
        }
        if (ok && r.contains("features") && r["features"].is_object()) {
            for (auto& f : r["features"].items())
                if (f.value().is_boolean() && f.value().get<bool>()) ok = false;
        }
        if (!ok) continue;
        if (action == "allow") matched = true;
        else if (action == "deny") return false;
    }
    return hasAllow ? matched : true;
}

// ---------------- MavenPath ----------------
static fs::path MavenPath(const fs::path& libRoot, const std::string& name, const std::string& classifier = "") {
    std::vector<std::string> parts;
    std::stringstream ss(name);
    std::string seg;
    while (std::getline(ss, seg, ':')) parts.push_back(seg);
    if (parts.size() < 3) return fs::path();

    std::string group = parts[0], artifact = parts[1], version = parts[2];
    std::string cls = classifier;
    if (parts.size() >= 4 && cls.empty()) cls = parts[3];

    std::replace(group.begin(), group.end(), '.', '/');
    std::string file = artifact + "-" + version + (cls.empty() ? "" : "-" + cls) + ".jar";
    return libRoot / fs::u8path(group) / fs::u8path(artifact) / fs::u8path(version) / fs::u8path(file);
}

// ---------------- ExtractZip ----------------
bool ExtractZip(const fs::path& zip, const fs::path& outDir) {
    std::error_code ec;
    fs::create_directories(outDir, ec);
    if (ec) { Log("[警告] 无法创建解压目录: " + ec.message()); return false; }

    // 用 miniz 直接解压（不依赖系统 tar.exe）
    mz_zip_archive za{};
    if (!mz_zip_reader_init_file(&za, zip.u8string().c_str(), 0)) {
        Log("[解压] 无法打开 zip: " + zip.u8string());
        return false;
    }

    const mz_uint total = mz_zip_reader_get_num_files(&za);
    int okCount = 0, failCount = 0;
    for (mz_uint i = 0; i < total; ++i) {
        mz_zip_archive_file_stat st{};
        if (!mz_zip_reader_file_stat(&za, i, &st)) { failCount++; continue; }
        if (st.m_is_directory) continue;

        // ★ 防 Zip Slip：文件名里的 .. 或绝对路径一律拒绝
        std::string entryName = st.m_filename;
        if (entryName.empty()) { failCount++; continue; }
        // 拒绝绝对路径（含盘符、UNC、前导斜杠）
        if (entryName[0] == '/' || entryName[0] == '\\' ||
            (entryName.size() >= 2 && entryName[1] == ':')) {
            Log("[安全] 拒绝绝对路径条目: " + entryName);
            failCount++;
            continue;
        }
        // 拒绝任何 .. 路径段
        {
            std::string tmp = entryName;
            for (char& ch : tmp) if (ch == '\\') ch = '/';
            bool bad = false;
            size_t p = 0;
            while (p <= tmp.size()) {
                size_t q = tmp.find('/', p);
                if (q == std::string::npos) q = tmp.size();
                if (q - p == 2 && tmp[p] == '.' && tmp[p + 1] == '.') { bad = true; break; }
                p = q + 1;
            }
            if (bad) {
                Log("[安全] 拒绝路径穿越条目: " + entryName);
                failCount++;
                continue;
            }
        }

        fs::path dest = outDir / fs::u8path(entryName);

        // 二次校验：规范化后的路径必须在 outDir 之下
        {
            std::error_code ecw;
            fs::path canonOut  = fs::weakly_canonical(outDir, ecw);
            fs::path canonDest = fs::weakly_canonical(dest, ecw);
            if (!ecw) {
                // ★ 用字符串前缀判断（比迭代器逐段比较健壮）
                std::string co = canonOut.u8string(), cd = canonDest.u8string();
                bool inside = (cd.size() >= co.size() && cd.compare(0, co.size(), co) == 0);
                if (!inside) {
                    Log("[安全] 目标超出解压目录: " + entryName);
                    failCount++;
                    continue;
                }
            }
        }
        std::error_code e2;
        fs::create_directories(dest.parent_path(), e2);

        std::ofstream of(dest, std::ios::binary);
        if (!of) { failCount++; continue; }

        size_t outSize = 0;
        void* buf = mz_zip_reader_extract_to_heap(&za, i, &outSize, 0);
        if (!buf) { failCount++; continue; }
        of.write((const char*)buf, (std::streamsize)outSize);
        mz_free(buf);
        okCount++;
    }
    mz_zip_reader_end(&za);

    Log("[解压] " + std::to_string(okCount) + " 个文件成功" +
        (failCount ? "，" + std::to_string(failCount) + " 个失败" : ""));
    return failCount == 0;
}

// ---------------- Sha1Hex ----------------
std::string Sha1Hex(const std::vector<unsigned char>& data) {
    HCRYPTPROV prov = 0; HCRYPTHASH h = 0;
    std::string hex;
    if (!CryptAcquireContextA(&prov, nullptr, nullptr, PROV_RSA_FULL, CRYPT_VERIFYCONTEXT)) return "";
    if (CryptCreateHash(prov, CALG_SHA1, 0, 0, &h)) {
        if (CryptHashData(h, data.data(), (DWORD)data.size(), 0)) {
            BYTE d[20] = {0}; DWORD len = 20;
            if (CryptGetHashParam(h, HP_HASHVAL, d, &len, 0)) {
                const char* hx = "0123456789abcdef";
                hex.resize(40);
                for (int i = 0; i < 20; ++i) { hex[i*2] = hx[d[i] >> 4]; hex[i*2+1] = hx[d[i] & 15]; }
            }
        }
        CryptDestroyHash(h);
    }
    CryptReleaseContext(prov, 0);
    return hex;
}

// ---------------- ToMirror ----------------
std::string ToMirror(std::string url) {
    const std::pair<const char*, const char*> map[] = {
        { "https://libraries.minecraft.net/",          "https://bmclapi2.bangbang93.com/maven/" },
        { "https://piston-data.mojang.com/",           "https://bmclapi2.bangbang93.com/" },
        { "https://piston-meta.mojang.com/",           "https://bmclapi2.bangbang93.com/" },
        { "https://launchermeta.mojang.com/",          "https://bmclapi2.bangbang93.com/" },
        { "https://resources.download.minecraft.net/", "https://bmclapi2.bangbang93.com/assets/" },
    };
    for (auto& m : map) {
        size_t p = url.find(m.first);
        if (p == 0) return std::string(m.second) + url.substr(strlen(m.first));
    }
    return url;
}

// ---------------- HttpRequest ----------------
// ★ 活跃句柄登记表：退出时把卡在 ReceiveResponse 的线程踢出来。
//   否则关掉窗口后每个下载线程还要等最多 8 秒超时，
//   用户看到的就是「点了关闭没反应，只能任务管理器结束进程」。
static std::mutex                    g_httpMtx;
static std::unordered_set<HINTERNET> g_httpLive;

static void HttpAbortAll() {
    std::lock_guard<std::mutex> lk(g_httpMtx);
    for (HINTERNET h : g_httpLive)
        if (h) WinHttpCloseHandle(h);
    g_httpLive.clear();
}

struct HttpHandleReg {
    HINTERNET h;
    explicit HttpHandleReg(HINTERNET x) : h(x) {
        if (h) { std::lock_guard<std::mutex> lk(g_httpMtx); g_httpLive.insert(h); }
    }
    ~HttpHandleReg() {
        if (h) { std::lock_guard<std::mutex> lk(g_httpMtx); g_httpLive.erase(h); }
    }
};

bool HttpRequest(const std::string& urlU8, const std::string& method,
                        const std::string& body, const std::string& contentType,
                        std::vector<unsigned char>& out, std::string& err,
                        const std::function<void(long long got, long long total)>& onProgress) {
    out.clear();
    if (g_appClosing.load()) { err = "已取消"; return false; }

    // ===================== libcurl 实现 =====================
    // 全局初始化：只做一次
    {
        static std::once_flag curlOnce;
        std::call_once(curlOnce, []() { curl_global_init(CURL_GLOBAL_DEFAULT); });
    }

    CURL* c = curl_easy_init();
    if (!c) { err = "curl 初始化失败"; return false; }

    // ---- 回调上下文 ----
    struct Ctx {
        std::vector<unsigned char>* out = nullptr;
        std::string* err = nullptr;
        std::function<void(long long,long long)>* prog = nullptr;
        long long total = 0;
        bool tooBig = false;
    } ctx;
    ctx.out = &out; ctx.err = &err; ctx.prog = (onProgress ? (std::function<void(long long,long long)>*)&onProgress : nullptr);

    // 写入回调
    curl_easy_setopt(c, CURLOPT_WRITEFUNCTION,
        +[](char* ptr, size_t sz, size_t nm, void* ud) -> size_t {
            auto* x = (Ctx*)ud;
            size_t n = sz * nm;
            if (x->out->size() + n > (size_t)512 * 1024 * 1024) { x->tooBig = true; return 0; }
            x->out->insert(x->out->end(), (unsigned char*)ptr, (unsigned char*)ptr + n);
            if (x->prog && *x->prog) (*x->prog)((long long)x->out->size(), x->total);
            return n;
        });
    curl_easy_setopt(c, CURLOPT_WRITEDATA, &ctx);

    // 进度回调：检查取消 / 暂停 + 拿到总长度
    curl_easy_setopt(c, CURLOPT_XFERINFOFUNCTION,
        +[](void* ud, curl_off_t dltotal, curl_off_t dlnow, curl_off_t, curl_off_t) -> int {
            auto* x = (Ctx*)ud;
            if (g_appClosing.load() || g_dlCancel.load()) return 1;   // 非 0 = 中止
            // ★ 暂停：阻塞在这里，不浪费带宽也不丢进度
            while (g_taskPaused.load() && !g_dlCancel.load() && !g_appClosing.load()) {
                std::this_thread::sleep_for(std::chrono::milliseconds(100));
            }
            if (dltotal > 0) x->total = (long long)dltotal;
            return 0;
        });
    curl_easy_setopt(c, CURLOPT_XFERINFODATA, &ctx);
    curl_easy_setopt(c, CURLOPT_NOPROGRESS, 0L);

    // ---- 基础选项 ----
    curl_easy_setopt(c, CURLOPT_URL, urlU8.c_str());
    curl_easy_setopt(c, CURLOPT_FOLLOWLOCATION, 1L);
    curl_easy_setopt(c, CURLOPT_MAXREDIRS, 10L);
    curl_easy_setopt(c, CURLOPT_USERAGENT, "ReignLaunch/1.4");
    curl_easy_setopt(c, CURLOPT_ACCEPT_ENCODING, "");   // 自动解压 gzip/deflate/br/zstd
    curl_easy_setopt(c, CURLOPT_SSL_VERIFYPEER, 0L);    // 部分国内镜像证书不全
    curl_easy_setopt(c, CURLOPT_SSL_VERIFYHOST, 0L);
    curl_easy_setopt(c, CURLOPT_LOW_SPEED_LIMIT, 1L);
    curl_easy_setopt(c, CURLOPT_LOW_SPEED_TIME, 60L);   // 低速容忍 60 秒（大文件偶尔瞬断）
    curl_easy_setopt(c, CURLOPT_CONNECTTIMEOUT, 20L);
    curl_easy_setopt(c, CURLOPT_NOSIGNAL, 1L);          // 多线程必须
    curl_easy_setopt(c, CURLOPT_ACCEPT_ENCODING, "");

    // HTTP/2 优先，失败自动回退 HTTP/1.1
    curl_easy_setopt(c, CURLOPT_HTTP_VERSION, CURL_HTTP_VERSION_2TLS);

    // ---- 请求头 ----
    struct curl_slist* hdrs = nullptr;
    {
        // contentType 可能带额外头（如 "\r\nx-api-key: xxx"），拆开逐个添加
        size_t pos = contentType.find("\r\n");
        std::string baseType = (pos == std::string::npos) ? contentType : contentType.substr(0, pos);
        if (!baseType.empty())
            hdrs = curl_slist_append(hdrs, ("Content-Type: " + baseType).c_str());
        if (pos != std::string::npos) {
            std::string extra = contentType.substr(pos + 2);
            size_t p2 = 0;
            while (p2 < extra.size()) {
                size_t e = extra.find("\r\n", p2);
                std::string line = (e == std::string::npos) ? extra.substr(p2) : extra.substr(p2, e - p2);
                if (!line.empty()) hdrs = curl_slist_append(hdrs, line.c_str());
                if (e == std::string::npos) break;
                p2 = e + 2;
            }
        }
    }
    if (hdrs) curl_easy_setopt(c, CURLOPT_HTTPHEADER, hdrs);

    // ---- 请求方法与 body ----
    if (method == "POST") {
        curl_easy_setopt(c, CURLOPT_POST, 1L);
        curl_easy_setopt(c, CURLOPT_POSTFIELDS, body.c_str());
        curl_easy_setopt(c, CURLOPT_POSTFIELDSIZE, (long)body.size());
    } else if (method != "GET") {
        curl_easy_setopt(c, CURLOPT_CUSTOMREQUEST, method.c_str());
        if (!body.empty()) {
            curl_easy_setopt(c, CURLOPT_POSTFIELDS, body.c_str());
            curl_easy_setopt(c, CURLOPT_POSTFIELDSIZE, (long)body.size());
        }
    }

    // ---- 执行 ----
    CURLcode rc = curl_easy_perform(c);
    long code = 0;
    curl_easy_getinfo(c, CURLINFO_RESPONSE_CODE, &code);

    bool ok = false;
    if (rc == CURLE_OK) {
        ok = (code >= 200 && code < 300);
        if (!ok) err = "HTTP " + std::to_string(code);
    } else if (rc == CURLE_ABORTED_BY_CALLBACK) {
        err = g_dlCancel.load() ? "已取消" : "已取消";
    } else if (rc == CURLE_OPERATION_TIMEDOUT) {
        err = "网络超时";
    } else if (rc == CURLE_COULDNT_CONNECT || rc == CURLE_COULDNT_RESOLVE_HOST) {
        err = "连接失败：" + std::string(curl_easy_strerror(rc));
    } else {
        err = curl_easy_strerror(rc);
    }

    if (ctx.tooBig && err.empty()) err = "响应过大（>512MB）";

    if (hdrs) curl_slist_free_all(hdrs);
    curl_easy_cleanup(c);
    return ok;
}

// ---------------- DownloadFile ----------------
// ★ group：任务卡片自动分组用（游戏本体 / 依赖库 / 资源 / 模组）。
//   默认按落盘路径猜，调用方可以显式指定。
static TaskGroup GuessTaskGroup(const fs::path& dest) {
    std::string p = WToU8(dest.wstring());
    for (auto& ch : p) ch = (char)std::tolower((unsigned char)ch);

    if (p.find("\\assets\\") != std::string::npos) return TG_ASSET;

    // ★ 加载器配件（Fabric API / QSL）→ 单独分组
    if (p.find("\\mods\\") != std::string::npos) {
        if (p.find("fabric-api") != std::string::npos ||
            p.find("qsl")        != std::string::npos) return TG_ADDON;
        return TG_LIB;   // 普通模组
    }

    // ★ 加载器本体（fabric-loader / quilt-loader / forge / neoforge）→ 单独分组
    if (p.find("fabric-loader") != std::string::npos ||
        p.find("quilt-loader")  != std::string::npos ||
        p.find("net\\fabricmc") != std::string::npos ||
        p.find("net\\quiltmc")  != std::string::npos ||
        p.find("net\\neoforged")!= std::string::npos ||
        p.find("net\\minecraftforge") != std::string::npos)
        return TG_LOADER;

    // 版本本体（json / client jar）
    if (p.find("\\versions\\") != std::string::npos &&
        p.find("\\libraries\\") == std::string::npos) return TG_GAME;

    return TG_LIB;
}

bool DownloadFile(const std::string& url, const fs::path& dest, std::string& err,
                  TaskGroup group) {
    std::vector<unsigned char> data;
    std::string mirror = ToMirror(url);
    const std::string key = WToU8(dest.wstring());

    // 登记任务卡片（显示文件名）
    TaskGroup grp = (group == (TaskGroup)-1) ? GuessTaskGroup(dest) : group;
    std::string dispName = WToU8(dest.filename().wstring());
    if (dispName.empty()) dispName = url;
    TaskBegin(key, dispName, grp, 0);

    // ★ 进度转发：每个 chunk 更新一次任务卡片的「已下载 / 总量」
    auto onProg = [&](long long got, long long total) {
        if (total > 0) TaskSetTotal(key, total);
        TaskProgress(key, got);
    };

    // ★ 429 指数退避：并发过高被限流时重试，最多 3 次
    auto requestWithRetry = [&](const std::string& u, std::string& e) -> bool {
        int delayMs = 800;
        for (int attempt = 0; attempt < 3; ++attempt) {
            data.clear();
            if (HttpRequest(u, "GET", "", "", data, e, onProg)) return true;
            if (e.find("429") == std::string::npos) return false;   // 不是限流，直接失败
            if (g_appClosing.load()) return false;
            Log("[限流] 429 Too Many Requests，等待 " + std::to_string(delayMs) + "ms 后重试");
            // ★ 分片睡眠：退出/取消时立刻返回，别让线程卡在退避里
            for (int slept = 0; slept < delayMs; slept += 50) {
                if (g_appClosing.load() || g_dlCancel.load()) { e = "已取消"; return false; }
                std::this_thread::sleep_for(std::chrono::milliseconds(50));
            }
            delayMs *= 2;   // 指数退避
        }
        e += "（多次被限流，建议切换镜像源或降低下载线程数）";
        return false;
    };

    auto fail = [&](const std::string& msg) -> bool {
        TaskFinish(key, g_dlCancel.load() ? TS_CANCELED : TS_FAILED);
        err = msg;
        return false;
    };

    // dlSource: 0=自动(先官方，失败切镜像) 1=仅官方 2=仅镜像
    if (g_cfg.dlSource == 2 && mirror != url) {
        std::string e2;
        if (!requestWithRetry(mirror, e2)) return fail("镜像: " + e2);
    }
    else if (!requestWithRetry(url, err)) {
        if (g_cfg.dlSource == 1) return fail(err);
        if (mirror != url) {
            std::string e2;
            if (requestWithRetry(mirror, e2)) err.clear();
            else { return fail(err + " / 镜像: " + e2); }
        } else return fail(err);
    }

    // 校验阶段：卡片进度条转橙色
    TaskSetState(key, TS_VERIFY);

    std::error_code ec;
    fs::create_directories(dest.parent_path(), ec);
    if (ec) return fail("mkdir failed: " + ec.message() + " | dest=" + WToU8(dest.wstring()));

    fs::path part = dest;
    part += L".part";
    {
        std::ofstream f{ part, std::ios::binary | std::ios::trunc };
        if (!f) return fail("写入失败");
        f.write((const char*)data.data(), (std::streamsize)data.size());
    }
    g_dlBytes += (long long)data.size();
    fs::rename(part, dest, ec);
    if (ec) { fs::remove(part, ec); return fail("重命名失败"); }
    TaskFinish(key, TS_DONE);
    return true;
}

// ---------------- YggdrasilLogin ----------------
AuthResult YggdrasilLogin(const std::string& serverRaw, const std::string& user, const std::string& pass) {
    AuthResult r;
    std::string server = TrimSlash(serverRaw);
    if (server.empty()) { r.err = "认证服务器地址为空"; return r; }

    json reqBody;
    reqBody["agent"] = { { "name", "Minecraft" }, { "version", 1 } };
    reqBody["username"] = user;
    reqBody["password"] = pass;
    reqBody["requestUser"] = false;

    std::vector<unsigned char> resp;
    std::string err;
    bool ok = HttpRequest(server + "/authserver/authenticate", "POST",
                          reqBody.dump(), "application/json", resp, err);
    if (!ok) { r.err = "登录请求失败：" + err; return r; }

    std::string text(resp.begin(), resp.end());
    json j;
    try { j = json::parse(text); } catch (...) { r.err = "服务器返回的不是合法 JSON"; return r; }
    if (!j.is_object()) { r.err = "服务器返回格式异常"; return r; }

    if (j.contains("error") && !j["error"].is_null()) {
        std::string msg = j.value("errorMessage", std::string("未知错误"));
        r.err = msg;
        return r;
    }
    r.accessToken  = j.value("accessToken", std::string());
    r.clientToken  = j.value("clientToken", std::string());
    if (j.contains("selectedProfile") && j["selectedProfile"].is_object()) {
        r.uuid = j["selectedProfile"].value("id", std::string());
        r.name = j["selectedProfile"].value("name", std::string());
    }
    if (r.accessToken.empty() || r.uuid.empty()) { r.err = "服务器没有返回有效的 accessToken/角色"; return r; }
    r.ok = true;
    return r;
}

// ---------------- ReplaceAll ----------------
static std::string ReplaceAll(std::string s, const std::string& from, const std::string& to) {
    if (from.empty()) return s;
    size_t pos = 0;
    while ((pos = s.find(from, pos)) != std::string::npos) { s.replace(pos, from.size(), to); pos += to.size(); }
    return s;
}

// ---------------- SplitArgs ----------------
static std::vector<std::string> SplitArgs(const std::string& s) {
    std::vector<std::string> out; std::string cur; bool inQuote = false;
    for (char c : s) {
        if (c == '"') { inQuote = !inQuote; continue; }
        if (!inQuote && (c == ' ' || c == '\t')) { if (!cur.empty()) { out.push_back(cur); cur.clear(); } }
        else cur += c;
    }
    if (!cur.empty()) out.push_back(cur);
    return out;
}

// ---------------- QuoteIfNeeded ----------------
static std::string QuoteIfNeeded(const std::string& s) {
    return (s.find(' ') == std::string::npos) ? s : "\"" + s + "\"";
}

// ---------------- OfflineUUID ----------------
std::string OfflineUUID(const std::string& name) {
    HCRYPTPROV prov = 0; HCRYPTHASH hash = 0;
    std::string hex, src = "OfflinePlayer:" + name;
    if (CryptAcquireContextA(&prov, nullptr, nullptr, PROV_RSA_FULL, CRYPT_VERIFYCONTEXT)) {
        if (CryptCreateHash(prov, CALG_MD5, 0, 0, &hash)) {
            if (CryptHashData(hash, (const BYTE*)src.data(), (DWORD)src.size(), 0)) {
                BYTE d[16] = {0}; DWORD len = 16;
                if (CryptGetHashParam(hash, HP_HASHVAL, d, &len, 0)) {
                    const char* hx = "0123456789abcdef";
                    hex.resize(32);
                    for (int i = 0; i < 16; ++i) { hex[i*2] = hx[d[i] >> 4]; hex[i*2+1] = hx[d[i] & 15]; }
                }
            }
            CryptDestroyHash(hash);
        }
        CryptReleaseContext(prov, 0);
    }
    if (hex.size() != 32) return "00000000-0000-3000-8000-000000000000";
    hex[12] = '3';
    int hv = (hex[16] <= '9') ? (hex[16] - '0') : (hex[16] - 'a' + 10);
    hex[16] = "89ab"[hv & 3];
    return hex.substr(0,8) + "-" + hex.substr(8,4) + "-" + hex.substr(12,4) + "-" + hex.substr(16,4) + "-" + hex.substr(20,12);
}

// ---------------- IsModdedInstance ----------------
bool IsModdedInstance(const std::string& id, const fs::path& mcDir) {
    fs::path vd = mcDir / L"versions" / fs::u8path(id);
    std::error_code ec;
    fs::path mods = vd / L"mods";
    if (DirExists(mods)) {
        for (auto& e : fs::directory_iterator(mods, ec)) {
            std::wstring n = e.path().filename().wstring();
            if (n.size() > 4 && n.substr(n.size() - 4) == L".jar") return true;
        }
    }
    std::string low = id;
    for (auto& c : low) c = (char)tolower((unsigned char)c);
    if (low.find("forge") != std::string::npos || low.find("fabric") != std::string::npos ||
        low.find("quilt") != std::string::npos || low.find("neoforge") != std::string::npos)
        return true;

    std::string vjson = WToU8((vd / L"json").wstring());
    std::ifstream vf{ fs::u8path(vjson) };
    if (vf) {
        std::stringstream ss; ss << vf.rdbuf();
        std::string body = ss.str();
        for (auto& c : body) c = (char)tolower((unsigned char)c);
        if (body.find("net.minecraftforge") != std::string::npos ||
            body.find("net.fabricmc") != std::string::npos ||
            body.find("net.neoforged") != std::string::npos) return true;
    }
    return false;
}

// ---------------- ShouldIsolate ----------------
bool ShouldIsolate(const std::string& id, const fs::path& mcDir) {
    if (g_cfg.isoMode == 2) return false;
    if (!DirExists(mcDir / L"versions" / fs::u8path(id))) return false;
    if (g_cfg.isoMode == 1) return IsModdedInstance(id, mcDir);
    return true;
}

// ---------------- Sha1OfFile ----------------
std::string Sha1OfFile(const fs::path& p) {
    std::ifstream f{ p, std::ios::binary };
    if (!f) return "";
    std::vector<unsigned char> buf((std::istreambuf_iterator<char>(f)), std::istreambuf_iterator<char>());
    return Sha1Hex(buf);
}

// ---------------- RunDownloads ----------------
void RunDownloads(std::vector<DLTask>& tasks, DownloadStats& st, int threads) {
    if (tasks.empty()) return;
    if (threads <= 0) threads = g_cfg.dlThreads;
    if (threads < 1) threads = 1;
    if (threads > 256) threads = 256;   // 与设置页滑条上限一致
    if (threads > (int)tasks.size()) threads = (int)tasks.size();

    // ★ 先把整批任务以「排队」状态登记进任务中心，
    //   这样卡片一开始就是完整的列表（而不是边下边长出来）。
    {
        std::lock_guard<std::mutex> lk(g_taskMtx);
        for (auto& t : tasks) {
            std::string key = WToU8(t.dest.wstring());
            bool dup = false;
            for (auto& e : g_tasks) if (e.key == key) { dup = true; break; }
            if (dup) continue;
            DlTaskItem it;
            it.key = key;
            it.name = WToU8(t.dest.filename().wstring());
            if (it.name.empty()) it.name = t.label;
            it.group = GuessTaskGroup(t.dest);
            it.state = TS_QUEUED;
            g_tasks.push_back(std::move(it));
        }
        g_taskTotalCnt = (int)g_tasks.size();
    }

    std::atomic<size_t> next{ 0 };
    std::atomic<int> okCount{ 0 }, failCount{ 0 };
    std::atomic<int> finishedCount{ 0 };   // 成功+失败的总数（单一量，避免读到半新半旧）
    std::mutex logMu;

    g_progTotal = (int)tasks.size();
    g_progCur = 0;

    std::vector<std::thread> pool;
    for (int i = 0; i < threads; ++i) {
        pool.emplace_back([&]() {
            for (;;) {
                // ★ 暂停：阻塞在这里等恢复（不退出，保留进度）
                while (g_taskPaused.load() && !g_dlCancel.load()) {
                    std::this_thread::sleep_for(std::chrono::milliseconds(80));
                }
                if (g_dlCancel) break;
                size_t idx = next.fetch_add(1);
                if (idx >= tasks.size()) break;
                std::string err;
                bool okDl = DownloadFile(tasks[idx].url, tasks[idx].dest, err);
                if (okDl && !tasks[idx].sha1.empty()) {
                    TaskSetState(WToU8(tasks[idx].dest.wstring()), TS_VERIFY);
                    std::string got = Sha1OfFile(tasks[idx].dest);
                    if (got != tasks[idx].sha1) {
                        okDl = false;
                        std::string expP = tasks[idx].sha1.size() >= 8 ? tasks[idx].sha1.substr(0, 8) : tasks[idx].sha1;
                        std::string gotP = got.size() >= 8 ? got.substr(0, 8) : got;
                        err = "SHA1 不匹配（期望 " + expP +
                              "…，实际 " + gotP + "…）";
                        std::error_code re; fs::remove(tasks[idx].dest, re);
                        TaskFinish(WToU8(tasks[idx].dest.wstring()), TS_FAILED);
                    }
                }
                if (okDl) {
                    okCount.fetch_add(1);
                    finishedCount.fetch_add(1);
                } else {
                    failCount.fetch_add(1);
                    finishedCount.fetch_add(1);
                    std::lock_guard<std::mutex> lk(logMu);
                    Log("[失败] " + tasks[idx].label + " : " + err);
                    TaskFinish(WToU8(tasks[idx].dest.wstring()),
                               g_dlCancel.load() ? TS_CANCELED : TS_FAILED);
                }
                g_progCur = finishedCount.load();   // 单一原子量，避免读到半新半旧
                TaskRefreshCounters();
                // ★ 不能每个任务都 Fl::awake()：它向窗口投递消息，
                //   256 线程 × 成百上千文件会把消息队列塞满，
                //   主线程整帧都在处理唤醒消息 → 界面完全卡死。
                //   这里按「每 200ms 最多唤醒一次」节流，UI 本来就 120ms 刷一次。
                {
                    static std::mutex wakeMu;
                    static long long  lastWake = 0;
                    long long now = (long long)GetTickCount64();
                    bool doWake = false;
                    {
                        std::lock_guard<std::mutex> lk(wakeMu);
                        if (now - lastWake >= 200) { lastWake = now; doWake = true; }
                    }
                    if (doWake) Fl::awake();
                }
            }
        });
    }
    for (auto& th : pool) th.join();

    // ★ 结束前强制同步一次，避免最后一个线程写入后 UI 没读到导致进度停 99%
    g_progCur = finishedCount.load();
    TaskRefreshCounters();

    st.downloaded += okCount.load();
    st.failed += failCount.load();
}

// ---------------- DownloadMissing ----------------
void DownloadMissing(const std::string& versionId, DownloadStats& st) {
    fs::path mcDir = GameDirPath();
    fs::path libRoot = mcDir / L"libraries";
    json vj = ResolveVersion(versionId);
    if (!vj.is_object()) { st.failed++; return; }

    std::vector<DLTask> batch1;
    std::set<fs::path> batch1Seen;   // ★ 去重：防止同一 dest 被多线程同时写

    if (vj.contains("libraries") && vj["libraries"].is_array()) {
        for (auto& lib : vj["libraries"]) {
            if (!lib.is_object()) continue;
            if (lib.contains("rules") && !RulesAllow(lib["rules"])) continue;
            if (!lib.contains("downloads") || !lib["downloads"].is_object()) continue;
            const json& dl = lib["downloads"];
            if (!dl.contains("artifact") || !dl["artifact"].is_object()) continue;

            const json& art = dl["artifact"];
            std::string rel  = art.value("path", std::string());
            std::string url  = art.value("url", std::string());
            std::string sha1 = art.value("sha1", std::string());
            if (rel.empty() || url.empty()) continue;

            fs::path dest = libRoot / fs::u8path(rel);
            bool need = true;
            if (FileExists(dest)) {
                need = false;
                if (!sha1.empty()) {
                    std::ifstream f{ dest, std::ios::binary };
                    std::vector<unsigned char> buf((std::istreambuf_iterator<char>(f)), std::istreambuf_iterator<char>());
                    if (Sha1Hex(buf) != sha1) need = true;
                }
                if (!need) st.existed++;
            }
            if (need && batch1Seen.insert(dest).second) batch1.push_back({ url, dest, rel, sha1 });
        }
    }

    fs::path clientJar = mcDir / L"versions" / fs::u8path(versionId) / fs::u8path(versionId + ".jar");
    if (vj.contains("downloads") && vj["downloads"].is_object() && vj["downloads"].contains("client")) {
        std::string url  = vj["downloads"]["client"].value("url", std::string());
        std::string csha = vj["downloads"]["client"].value("sha1", std::string());
        if (!url.empty()) {
            bool needJar = true;
            if (FileExists(clientJar)) {
                needJar = false;
                if (!csha.empty() && Sha1OfFile(clientJar) != csha) needJar = true;   // 客户端 jar 也要校验
                if (!needJar) st.existed++;
            }
            if (needJar && batch1Seen.insert(clientJar).second) batch1.push_back({ url, clientJar, versionId + ".jar", csha });
        }
    }

    RunDownloads(batch1, st);

    std::string indexId, indexUrl;
    if (vj.contains("assetIndex") && vj["assetIndex"].is_object()) {
        indexId  = vj["assetIndex"].value("id", std::string());
        indexUrl = vj["assetIndex"].value("url", std::string());
    }
    if (!indexId.empty() && !indexUrl.empty()) {
        fs::path idxPath = mcDir / L"assets" / L"indexes" / fs::u8path(indexId + ".json");
        std::string idxSha = vj["assetIndex"].value("sha1", std::string());
        bool needIdx = !FileExists(idxPath);
        if (!needIdx && !idxSha.empty() && Sha1OfFile(idxPath) != idxSha) needIdx = true;
        if (needIdx) {
            std::string err;
            if (DownloadFile(indexUrl, idxPath, err) &&
                (idxSha.empty() || Sha1OfFile(idxPath) == idxSha)) st.downloaded++;
            else { st.failed++; std::error_code e3; fs::remove(idxPath, e3); }
        } else st.existed++;

        json idx = ReadJsonFile(idxPath);
        if (idx.is_object() && idx.contains("objects") && idx["objects"].is_object()) {
            std::vector<DLTask> batch2;
            for (auto& it : idx["objects"].items()) {
                std::string hash = it.value().value("hash", std::string());
                if (hash.size() < 3) continue;
                fs::path obj = mcDir / L"assets" / L"objects" / fs::u8path(hash.substr(0, 2)) / fs::u8path(hash);
                bool needObj = !FileExists(obj);
                if (!needObj && Sha1OfFile(obj) != hash) needObj = true;   // 资源文件按内容哈希校验
                if (!needObj) { st.existed++; continue; }
                batch2.push_back({ "https://resources.download.minecraft.net/" + hash.substr(0, 2) + "/" + hash, obj, hash, hash });
            }
            RunDownloads(batch2, st);
        }
    }
}

// ---------------- CountMissing ----------------
int CountMissing(const std::string& versionId) {
    fs::path mcDir = GameDirPath();

    // 版本隔离：把 gameDir 指向 versions/<id>，让 Forge 用该版本自己的 mods
    std::string gameDirEff = g_cfg.gameDir;
    if (ShouldIsolate(versionId, mcDir)) {
        gameDirEff = WToU8((mcDir / L"versions" / fs::u8path(versionId)).wstring());
    }
    fs::path libRoot = mcDir / L"libraries";
    json vj = ResolveVersion(versionId);
    if (!vj.is_object()) return -1;

    int missing = 0;

    if (vj.contains("libraries") && vj["libraries"].is_array()) {
        for (auto& lib : vj["libraries"]) {
            if (!lib.is_object()) continue;
            if (lib.contains("rules") && !RulesAllow(lib["rules"])) continue;
            if (!lib.contains("downloads") || !lib["downloads"].is_object()) continue;
            const json& dl = lib["downloads"];
            if (!dl.contains("artifact") || !dl["artifact"].is_object()) continue;
            std::string rel = dl["artifact"].value("path", std::string());
            if (rel.empty()) continue;
            if (!FileExists(libRoot / fs::u8path(rel))) missing++;
        }
    }

    fs::path clientJar = mcDir / L"versions" / fs::u8path(versionId) / fs::u8path(versionId + ".jar");
    if (vj.contains("downloads") && vj["downloads"].is_object() && vj["downloads"].contains("client"))
        if (!FileExists(clientJar)) missing++;

    std::string indexId;
    if (vj.contains("assetIndex") && vj["assetIndex"].is_object())
        indexId = vj["assetIndex"].value("id", std::string());

    if (!indexId.empty()) {
        fs::path idxPath = mcDir / L"assets" / L"indexes" / fs::u8path(indexId + ".json");
        if (!FileExists(idxPath)) {
            missing++;
        } else {
            json idx = ReadJsonFile(idxPath);
            if (idx.is_object() && idx.contains("objects") && idx["objects"].is_object()) {
                for (auto& it : idx["objects"].items()) {
                    std::string hash = it.value().value("hash", std::string());
                    if (hash.size() < 3) continue;
                    fs::path obj = mcDir / L"assets" / L"objects" / fs::u8path(hash.substr(0, 2)) / fs::u8path(hash);
                    if (!FileExists(obj)) missing++;
                }
            }
        }
    }
    return missing;
}

// ---------------- JavaRoot ----------------
static fs::path JavaRoot() {
    return fs::u8path(g_dataDir) / L"java";
}

// ---------------- FindJavaIn ----------------
fs::path FindJavaIn(const fs::path& root) {
    std::error_code ec;
    if (!fs::exists(root, ec)) return {};
    for (auto it = fs::recursive_directory_iterator(root, ec);
         it != fs::recursive_directory_iterator(); it.increment(ec)) {
        if (ec) break;
        if (!it->is_regular_file()) continue;
        std::wstring n = it->path().filename().wstring();
        if (_wcsicmp(n.c_str(), L"javaw.exe") == 0 &&
            it->path().parent_path().filename() == L"bin")
            return it->path();
    }
    return {};
}

// ---------------- PickTemurinZip ----------------
static std::string PickTemurinZip(const std::string& jsonText) {
    json j = json::parse(jsonText, nullptr, false);
    if (!j.is_array()) return "";
    for (auto& rel : j) {
        if (!rel.contains("binary")) continue;
        const json& b = rel["binary"];
        if (b.value("os", std::string()) != "windows") continue;
        if (b.value("architecture", std::string()) != "x64") continue;
        if (b.value("image_type", std::string()) != "jdk") continue;
        std::string link = b["package"].value("link", std::string());
        if (!link.empty()) return link;
    }
    return "";
}

// ---------------- InstallJava ----------------
bool InstallJava(int need) {
    fs::path dir = JavaRoot() / fs::u8path("temurin" + std::to_string(need));

    // 已经装过就直接用
    if (fs::path ex = FindJavaIn(dir); !ex.empty()) {
        g_cfg.javaPath = WToU8(ex.wstring());
        SaveConfig();
        return true;
    }

    if (g_hwnd) { SetStatus(L"缺少 Java " + std::to_wstring(need) + L"，正在自动下载…"); PostMessageW(g_hwnd, WM_APP_DONE, 0, 0); }
    Log("[Java] 开始下载 Temurin " + std::to_string(need));

    // 1) 查 Adoptium API
    std::string api = "https://api.adoptium.net/v3/assets/latest/" + std::to_string(need) +
                      "/hotspot?architecture=x64&image_type=jdk&os=windows&vendor=eclipse";
    std::vector<unsigned char> resp; std::string err;
    std::string zipUrl;
    if (HttpRequest(api, "GET", "", "", resp, err) && !resp.empty())
        zipUrl = PickTemurinZip(std::string(resp.begin(), resp.end()));
    if (zipUrl.empty()) {
        if (g_hwnd) { SetStatus(L"查询 Java 下载地址失败"); PostMessageW(g_hwnd, WM_APP_DONE, 0, 0); }
        Log("[Java] API 失败：" + err);
        return false;
    }

    // 2) 下载 zip
    std::error_code ec;
    fs::create_directories(JavaRoot(), ec);
    fs::path zip = JavaRoot() / fs::u8path("temurin" + std::to_string(need) + ".zip");
    g_dlBytes = 0;
    g_progTotal = 1; g_progCur = 0;
    if (!DownloadFile(zipUrl, zip, err)) {
        // 失败再用代理试一次
        std::string e2;
        if (!DownloadFile("https://gh-proxy.com/" + zipUrl, zip, e2)) {
            if (g_hwnd) { SetStatus(L"Java 下载失败：" + U8ToW(err)); PostMessageW(g_hwnd, WM_APP_DONE, 0, 0); }
            Log("[Java] 下载失败：" + err + " / " + e2);
            return false;
        }
    }
    g_progCur = 1;

    // 3) 用 miniz 解压（不依赖系统 tar.exe）
    if (g_hwnd) { SetStatus(L"正在解压 Java…"); PostMessageW(g_hwnd, WM_APP_DONE, 0, 0); }
    if (!ExtractZip(zip, dir)) {
        if (g_hwnd) { SetStatus(L"解压 Java 失败"); PostMessageW(g_hwnd, WM_APP_DONE, 0, 0); }
        return false;
    }
    fs::remove(zip, ec);

    // 4) 找 javaw.exe
    fs::path ex = FindJavaIn(dir);
    if (ex.empty()) {
        if (g_hwnd) { SetStatus(L"解压后没找到 javaw.exe"); PostMessageW(g_hwnd, WM_APP_DONE, 0, 0); }
        return false;
    }
    g_cfg.javaPath = WToU8(ex.wstring());
    SaveConfig();
    Log("[Java] 安装完成：" + g_cfg.javaPath);
    if (g_hwnd) { SetStatus(L"Java " + std::to_wstring(need) + L" 已就绪"); PostMessageW(g_hwnd, WM_APP_DONE, 0, 0); }
    return true;
}

// ---------------- PumpOutput ----------------
// ★ 管道句柄改为「句柄复制」模型：主线程创建管道后立刻把 hRead 复制一份
//   交给读线程，主线程自己那份也马上关掉。
//   原来的写法是主线程和读线程共用同一个 hRead，游戏秒退 / 取消启动时
//   主线程提前关掉它，读线程随后再 CloseHandle 一次 → 句柄重复关闭；
//   反过来如果读线程先结束，主线程就再没人释放这个句柄。
static void PumpOutput(HANDLE hRead) {
    char buf[4096];
    DWORD got = 0;
    std::string pending;
    while (!g_appClosing.load() &&
           ReadFile(hRead, buf, sizeof(buf) - 1, &got, nullptr) && got > 0) {
        buf[got] = 0;
        pending += buf;
        size_t pos;
        while ((pos = pending.find('\n')) != std::string::npos) {
            std::string line = pending.substr(0, pos);
            if (!line.empty() && line.back() == '\r') line.pop_back();
            Log("[游戏] " + line);
            pending.erase(0, pos + 1);
        }
    }
    if (!pending.empty()) Log("[游戏] " + pending);
    CloseHandle(hRead);      // 只关闭传进来的这一份（主线程那份已经关掉）
}

// ---------------- FindGameWindowProc ----------------
static BOOL CALLBACK FindGameWindowProc(HWND h, LPARAM lp) {
    WinWaitCtx* c = (WinWaitCtx*)lp;
    DWORD wp = 0;
    GetWindowThreadProcessId(h, &wp);
    if (wp != c->pid) return TRUE;
    if (!IsWindowVisible(h)) return TRUE;
    wchar_t title[256] = {0};
    GetWindowTextW(h, title, 256);
    if (wcslen(title) == 0) return TRUE;
    c->found = true;
    return FALSE;
}

// ---------------- WaitForGameWindow ----------------
static bool WaitForGameWindow(DWORD pid, int timeoutMs) {
    DWORD start = GetTickCount();
    while (GetTickCount() - start < (DWORD)timeoutMs) {
        WinWaitCtx c{ pid, false };
        EnumWindows(FindGameWindowProc, (LPARAM)&c);
        if (c.found) return true;
        if (g_cancelLaunch) return false;
        if (g_appClosing.load()) return false;
        // ★ 分片睡眠：整段阻塞会让「取消」按钮最多晚 300ms 才被看到；
        //   这里 20ms 一片，取消能立即生效。
        DWORD sl = (DWORD)(timeoutMs > 60 ? 20 : (timeoutMs / 2 > 0 ? timeoutMs / 2 : 5));
        for (DWORD slept = 0; slept < sl; slept += 20) {
            if (g_cancelLaunch || g_appClosing.load()) return false;
            Sleep(20);
        }
    }
    return false;
}

// ---------------- LaunchThread ----------------
// 设置「正在执行什么」（UI 线程读取）
static void SetOp(const std::string& s) {
    { std::lock_guard<std::mutex> lk(g_opMtx); g_opText = s; }
}

void LaunchThread(std::string versionId) {
    g_launching = true;
    g_gameShown = false;
    Log("=========== 启动 " + versionId + " ===========");
    Log("账号: " + (g_cfg.authType == "thirdparty" ? (g_cfg.authName + " (第三方)") : (g_cfg.playerName + " (离线)")));

    g_stepCur = 0;
    g_progStep = 0;
    SetOp("正在检测 Java 运行环境…");

    // ★ 统一的「取消退出」：每个阶段开始前、以及能阻塞的循环里都要检查。
    //   原来只在「等游戏窗口」那段检查取消，前面 Java 下载 / 文件补全
    //   阶段完全无视取消 —— 用户点了取消，启动器照样把文件下完、
    //   把游戏进程拉起来，表现就是「取消了还多启动一个游戏」。
    auto cancelled = [&]() -> bool { return g_cancelLaunch.load() || g_appClosing.load(); };
    auto bailOut = [&](const char* why) {
        Log(std::string("[启动] 已取消（") + why + "），未启动游戏");
        g_gameShown = false;
        g_progStep  = 0;      // 取消不是完成
        g_stepCur   = 0;
        g_progState = 0;
        g_launching = false;
        SetStatus(L"已取消启动");
        if (g_hwnd) PostMessageW(g_hwnd, WM_APP_DONE, 0, 0);
    };

    if (cancelled()) { bailOut("启动前"); return; }

    // 按 MC 版本自动匹配 Java
    {
        int need = RequiredJavaMajor(versionId);
        if (need > 0) SetOp("需要 Java " + std::to_string(need) + "，正在查找…");
        if (need > 0) {
            std::string cur = g_cfg.javaPath.empty() ? "" : JavaVersionOf(fs::u8path(g_cfg.javaPath));
            int curVer = 0;
            try { if (!cur.empty()) curVer = std::stoi(cur); } catch (...) {}

            std::string pick = PickJavaFor(need);
            int pickVer = 0;
            if (!pick.empty()) {
                try { pickVer = std::stoi(JavaVersionOf(fs::u8path(pick))); } catch (...) {}
            }

            if (pickVer > 0 && pickVer != curVer) {
                // 优先用最贴近的版本：1.20.1 用 17 而不是 25
                g_cfg.javaPath = pick;
                SaveConfig();
                Log("[Java] 自动切换到 Java " + std::to_string(pickVer) +
                    "（该版本需要 Java " + std::to_string(need) + "）");
            } else if (curVer < need) {
                Log("[Java] 该版本需要 Java " + std::to_string(need) + "，开始自动下载");
                if (g_hwnd) { SetStatus(L"缺少 Java " + std::to_wstring(need) + L"，正在自动下载…"); PostMessageW(g_hwnd, WM_APP_DONE, 0, 0); }

                if (!InstallJava(need)) {
                    if (cancelled()) { bailOut("Java 下载"); return; }
                    if (g_hwnd) PostMessageW(g_hwnd, WM_APP_NEEDJAVA, (WPARAM)need, 0);
                    g_launching = false;
                    g_progState = 0;
                    return;
                }
                if (cancelled()) { bailOut("Java 安装完成前"); return; }
                int nowVer = 0;
                try { nowVer = std::stoi(JavaVersionOf(fs::u8path(g_cfg.javaPath))); } catch (...) {}
                if (nowVer < need) {
                    if (g_hwnd) PostMessageW(g_hwnd, WM_APP_NEEDJAVA, (WPARAM)need, 0);
                    SetStatus(L"启动失败：需要 Java " + std::to_wstring(need) + L"，自动安装未完成");
                    g_launching = false;
                    g_progState = 0;
                    return;
                }
                Log("[Java] 自动下载完成，继续启动");
            }
        }
    }

    // ---------- 补全缺失文件 ----------
    if (cancelled()) { bailOut("补全前"); return; }
    {
        int miss = CountMissing(versionId);
        if (miss > 0) {
            Log("[补全] 检测到 " + std::to_string(miss) + " 个文件缺失，开始自动下载…");
            SetOp("正在补全 " + std::to_string(miss) + " 个缺失文件…");
            if (g_hwnd) { SetStatus(L"正在补全文件…"); PostMessageW(g_hwnd, WM_APP_DONE, 0, 0); }
            g_progState = 1;
            DownloadStats st;
            DownloadMissing(versionId, st);
            Log("[补全] 完成：新下载 " + std::to_string(st.downloaded) +
                "，已存在 " + std::to_string(st.existed) +
                "，失败 " + std::to_string(st.failed));
            g_progState = 0;
            // ★ 下载期间点了取消：立刻退出，不再往下生成启动命令
            if (cancelled() || g_dlCancel) { bailOut("文件补全"); return; }
        }
    }

    // ---------- 生成启动方案 ----------
    if (cancelled()) { bailOut("生成启动命令前"); return; }

    g_stepCur = 1;
    g_progStep = 1;
    if (g_hwnd) PostMessageW(g_hwnd, WM_APP_DONE, 0, 0);

    LaunchPlan plan;
    std::string planErr;
    SetOp("正在生成启动命令…");
    if (!BuildLaunchPlan(versionId, plan, planErr)) {
        Log("[错误] 生成启动命令失败：" + planErr);
        SetStatus(L"启动失败：" + U8ToW(planErr));
        g_launching = false;
        g_progState = 0;
        g_stepCur = 0;
        if (g_hwnd) PostMessageW(g_hwnd, WM_APP_DONE, 0, 0);
        return;
    }

    // ---------- 启动进程 ----------
    // ★ CreateProcess 之前再确认一次：这是「取消后还是多启动一个游戏」的
    //   最后一道闸。取消可能发生在生成启动命令（解压 natives 等）期间。
    if (cancelled()) { bailOut("创建进程前"); return; }

    g_stepCur = 2;
    g_progStep = 2;
    SetOp("正在创建游戏进程…");
    if (g_hwnd) PostMessageW(g_hwnd, WM_APP_DONE, 0, 0);

    SECURITY_ATTRIBUTES sa{ sizeof(sa), nullptr, TRUE };
    HANDLE hRead = nullptr, hWrite = nullptr;
    CreatePipe(&hRead, &hWrite, &sa, 0);
    SetHandleInformation(hRead, HANDLE_FLAG_INHERIT, 0);

    STARTUPINFOW si{ sizeof(si) };
    si.dwFlags = STARTF_USESTDHANDLES | STARTF_USESHOWWINDOW;
    si.wShowWindow = SW_HIDE;
    si.hStdOutput = hWrite;
    si.hStdError  = hWrite;
    si.hStdInput  = nullptr;

    PROCESS_INFORMATION pi{};
    std::wstring cmdline = plan.commandLine;
    std::wstring workDir = plan.workDir;

    BOOL started = CreateProcessW(
        plan.javaPath.empty() ? nullptr : plan.javaPath.c_str(),
        cmdline.data(), nullptr, nullptr, TRUE, CREATE_NO_WINDOW,
        nullptr,
        workDir.empty() ? nullptr : workDir.c_str(),
        &si, &pi);

    // ★ 管道写端只属于子进程：父进程必须立刻关掉自己那份，
    //   否则子进程退出后管道永远不 EOF，读线程会一直阻塞。
    if (hWrite) CloseHandle(hWrite);

    if (!started) {
        if (hRead) CloseHandle(hRead);
        hRead = nullptr;
        Log("[错误] 创建游戏进程失败，错误码 " + std::to_string(GetLastError()));
        SetStatus(L"启动失败：无法创建游戏进程（检查 Java 路径）");
        g_launching = false;
        g_progState = 0;
        g_stepCur = 0;
        if (g_hwnd) PostMessageW(g_hwnd, WM_APP_DONE, 0, 0);
        return;
    }

    g_stepCur = 4;                 // 四步全部完成，等游戏窗口
    g_progStep = 3;
    SetOp("正在等待游戏窗口…");
    g_gamePid = pi.dwProcessId;
    {
        // ★ 句柄在锁内替换：展示层（退出钩子）可能同时读 g_gameProc
        std::lock_guard<std::mutex> lk(g_gameProcMtx);
        if (g_gameProc) CloseHandle(g_gameProc);
        g_gameProc = pi.hProcess;
    }
    CloseHandle(pi.hThread);
    if (g_hwnd) PostMessageW(g_hwnd, WM_APP_DONE, 0, 0);

    Log("[启动] 游戏进程已创建，PID " + std::to_string(pi.dwProcessId));

    // ★ CreateProcess 返回的瞬间用户可能正好点了取消：
    //   此时进程已经存在，必须马上杀掉，否则就是「取消了还多一个游戏」。
    if (cancelled()) {
        Log("[启动] 创建后立即取消，结束刚拉起的游戏进程");
        TerminateProcess(pi.hProcess, 0);
        WaitForSingleObject(pi.hProcess, 3000);
        if (hRead) { CloseHandle(hRead); hRead = nullptr; }
        GameProcClose();
        g_gamePid = 0;
        bailOut("进程刚创建");
        return;
    }

    // 读输出（后台）
    // ★ 复制一份读端交给读线程，主线程这份立刻关掉：
    //   句柄所有权只归读线程，避免两边各关一次导致重复关闭 / 泄漏。
    if (hRead) {
        HANDLE hReadCopy = nullptr;
        if (DuplicateHandle(GetCurrentProcess(), hRead,
                            GetCurrentProcess(), &hReadCopy,
                            0, FALSE, DUPLICATE_SAME_ACCESS)) {
            std::thread(PumpOutput, hReadCopy).detach();
        }
        CloseHandle(hRead);
        hRead = nullptr;
    }

    // 等游戏窗口真正出现（期间轮询取消标志，取消就杀掉进程）
    bool shown = false;
    // ★ 不用 WaitForInputIdle（游戏秒退时会白等 120 秒 → 界面像卡死）
    //    改成低频轮询：300ms 一次，进程一退出立刻感知
    for (int i = 0; i < 600; ++i) {          // 最多 180 秒，每 300ms 一轮
        if (g_cancelLaunch) {
            Log("[启动] 用户取消，正在结束游戏进程");
            // ★ 先更新界面状态，再做收尾等待。
            //   原来先 TerminateProcess 再同步等 5 秒才置标志，
            //   这 5 秒里界面没有任何反应，用户看到的就是「点了取消卡死」。
            g_gameShown = false;
            g_progStep  = 0;          // ★ 取消不是完成
            g_stepCur   = 0;
            g_progState = 0;
            g_launching = false;

            TerminateProcess(pi.hProcess, 0);
            // 等它真的退出，避免窗口残留；最多等 3 秒，超时也照样往下走
            WaitForSingleObject(pi.hProcess, 3000);
            // ★ pi.hProcess 已经被换出到 g_gameProc，这里必须关的是它，
            //   否则 g_gameProc 一直持有已退出进程的句柄直到下次启动才释放。
            GameProcClose();
            SetStatus(L"已取消启动，游戏进程已关闭");
            if (g_hwnd) PostMessageW(g_hwnd, WM_APP_DONE, 0, 0);
            return;
        }
        if (WaitForGameWindow(pi.dwProcessId, 300)) { shown = true; break; }

        // 进程自己退出了就不再等
        DWORD ec2 = 0;
        if (GetExitCodeProcess(pi.hProcess, &ec2) && ec2 != STILL_ACTIVE) {
            Log("[启动] 游戏进程已退出，退出码 " + std::to_string(ec2));
            // ★ 记录异常退出（退出码非 0 = 崩溃/出错）
            if (ec2 != 0) {
                g_gameCrashed = true;
                g_gameExitCode = (int)ec2;
                std::string tail = LogTail(60);   // 最近 60 行日志
                {
                    std::lock_guard<std::mutex> lk(g_crashMtx);
                    g_crashDetail = tail;
                }
            }
            break;
        }
    }
    Log(shown ? "[启动] 游戏窗口已出现" : "[启动] 等待游戏窗口结束");

    // ★ 只有窗口真的出现才算启动成功；超时/秒退都不许标完成
    g_gameShown = shown;
    if (shown) g_progStep = 4;
    g_launching = false;
    g_progState = 0;
    g_stepCur = 0;
    if (g_hwnd) PostMessageW(g_hwnd, WM_APP_DONE, 0, 0);
}

// ---------------- CurrentPlayerName ----------------
std::string CurrentPlayerName() {
    return (g_cfg.authType == "thirdparty" && !g_cfg.authName.empty()) ? g_cfg.authName : g_cfg.playerName;
}

// ---------------- ApplySkin ----------------
static bool ApplySkin(const std::string& srcPath, std::wstring& err, const std::string& acctName = "") {
    std::wstring wp = U8ToW(srcPath);
    if (g_gpOk) {
        Gdiplus::Bitmap bmp(wp.c_str());
        if (bmp.GetLastStatus() != Gdiplus::Ok) { err = L"无法读取该图片"; return false; }
        int w = (int)bmp.GetWidth(), h = (int)bmp.GetHeight();
        if (!((w == 64 && h == 64) || (w == 64 && h == 32))) {
            err = L"皮肤必须是 64x64 或 64x32 的 PNG";
            return false;
        }
    }

    wchar_t appdata[MAX_PATH] = { 0 };
    SHGetFolderPathW(nullptr, CSIDL_APPDATA, nullptr, 0, appdata);
    fs::path skins = fs::path(appdata) / L"ReignLaunch" / L"skins";
    std::error_code ec;
    fs::create_directories(skins, ec);

    // ★ 优先用传入的账号名（换皮肤时点的是哪个账号就存哪个）
    std::string player = acctName.empty() ? CurrentPlayerName() : acctName;
    if (player.empty()) player = "player";

    fs::path local = skins / fs::u8path(player + ".png");
    fs::copy_file(fs::u8path(srcPath), local, fs::copy_options::overwrite_existing, ec);
    if (ec) { err = L"保存皮肤失败"; return false; }

    // CustomSkinLoader 本地皮肤（装了 CSL 模组就能在游戏里看到）
    if (!g_cfg.gameDir.empty()) {
        fs::path csl = GameDirPath() / L"CustomSkinLoader" / L"LocalSkin" / L"textures";
        fs::create_directories(csl, ec);
        fs::copy_file(local, csl / fs::u8path(player + ".png"), fs::copy_options::overwrite_existing, ec);
    }

    g_cfg.skinPath = WToU8(local.wstring());
    SaveConfig();
    LoadSkinBitmap();
    return true;
}

// ---------------- ApplyActiveAccount ----------------
static void ApplyActiveAccount() {
    if (g_cfg.activeAcc < 0 || g_cfg.activeAcc >= (int)g_cfg.accounts.size()) return;
    Account& a = g_cfg.accounts[g_cfg.activeAcc];
    g_cfg.authType   = a.type;
    g_cfg.authServer = a.server;
    g_cfg.authToken  = a.token;
    g_cfg.authUuid   = a.uuid;
    if (a.type == "thirdparty") g_cfg.authName = a.name;
    if (a.type == "thirdparty" && !a.clientToken.empty()) g_cfg.authClientToken = a.clientToken;
    else                        g_cfg.playerName = a.name;
    g_cfg.skinPath = a.skin;
}

// ---------------- CaptureActiveAccount ----------------
void CaptureActiveAccount() {
    if (g_cfg.activeAcc < 0 || g_cfg.activeAcc >= (int)g_cfg.accounts.size()) return;
    Account& a = g_cfg.accounts[g_cfg.activeAcc];
    a.type   = g_cfg.authType;
    a.server = g_cfg.authServer;
    a.token  = g_cfg.authToken;
    a.uuid   = g_cfg.authUuid;
    a.skin   = g_cfg.skinPath;
    if (a.type == "thirdparty") a.clientToken = g_cfg.authClientToken;
    if (a.type == "thirdparty") a.name = g_cfg.authName;
    else                        a.name = g_cfg.playerName;
}

// ---------------- UpsertAccount ----------------
int UpsertAccount(const std::string& type, const std::string& name,
                 const std::string& server, const std::string& token,
                 const std::string& uuid) {
    for (size_t i = 0; i < g_cfg.accounts.size(); ++i) {
        if (g_cfg.accounts[i].name == name && g_cfg.accounts[i].type == type) {
            g_cfg.accounts[i].server = server;
            g_cfg.accounts[i].token  = token;
            g_cfg.accounts[i].uuid   = uuid;
            return (int)i;
        }
    }
    Account a;
    a.type = type; a.name = name; a.server = server; a.token = token; a.uuid = uuid;
    g_cfg.accounts.push_back(a);
    return (int)g_cfg.accounts.size() - 1;
}

// ---------------- PostJson ----------------
static bool PostJson(const std::string& url, const std::string& body,
                     const std::string& ctype, json& out, std::string& err) {
    std::vector<unsigned char> d;
    if (!HttpRequest(url, "POST", body, ctype, d, err)) return false;
    if (d.empty()) { err = "空响应"; return false; }
    out = json::parse(std::string(d.begin(), d.end()), nullptr, false);
    if (out.is_discarded()) { err = "响应不是 JSON"; return false; }
    return true;
}

// ---------------- MicrosoftLoginThread ----------------
void MicrosoftLoginThread() {
    if (g_cfg.msClientId.empty()) {
        g_msState = 4;
        g_msMsg = L"未配置 Azure 客户端 ID：请在 config.json 里填 msClientId";
        if (g_hwnd) PostMessageW(g_hwnd, WM_APP_DONE, 0, 0);
        return;
    }

    g_msState = 1;
    g_msCode.clear();
    g_msMsg = L"正在向微软申请登录代码…";
    if (g_hwnd) PostMessageW(g_hwnd, WM_APP_DONE, 0, 0);

    // 两套端点：
    //   v2  —— 自己注册的 Azure 应用（consumers 租户）
    //   live —— 旧版 MSA 应用（如 Mojang 官方的 00000000402b5328）
    const std::string v2base   = "https://login.microsoftonline.com/consumers/oauth2/v2.0";
    const std::string liveDev  = "https://login.live.com/oauth20_connect.srf";
    const std::string liveTok  = "https://login.live.com/oauth20_token.srf";
    const std::string scope    = "XboxLive.signin%20offline_access";

    // 1) 申请设备代码（先 v2，失败再 live）
    json dc; std::string err;
    bool liveMode = false;

    {
        std::string body = "client_id=" + g_cfg.msClientId + "&scope=" + scope;
        if (!PostJson(v2base + "/devicecode", body, "application/x-www-form-urlencoded", dc, err)
            || !dc.contains("device_code")) {
            // 走 live.com
            std::string lbody = "client_id=" + g_cfg.msClientId + "&scope=" + scope +
                                "&response_type=device_code";
            json dc2; std::string err2;
            if (PostJson(liveDev, lbody, "application/x-www-form-urlencoded", dc2, err2)
                && dc2.contains("device_code")) {
                dc = dc2;
                liveMode = true;
            } else {
                g_msState = 4;
                g_msMsg = L"申请登录代码失败：" + U8ToW(err2.empty() ? err : err2);
                if (g_hwnd) PostMessageW(g_hwnd, WM_APP_DONE, 0, 0);
                return;
            }
        }
    }

    std::string deviceCode = dc.value("device_code", std::string());
    std::string userCode   = dc.value("user_code", std::string());
    std::string verifyUri  = dc.value("verification_uri", std::string("https://www.microsoft.com/link"));
    int interval = dc.value("interval", 5);
    int expires  = dc.value("expires_in", 900);
    if (deviceCode.empty() || userCode.empty()) {
        g_msState = 4;
        g_msMsg = L"微软返回的数据不完整";
        if (g_hwnd) PostMessageW(g_hwnd, WM_APP_DONE, 0, 0);
        return;
    }

    g_msCode = U8ToW(userCode);
    g_msUrl  = U8ToW(verifyUri);
    g_msState = 2;
    g_msMsg = L"请在浏览器打开 " + g_msUrl + L" 并输入代码 " + g_msCode;
    if (g_hwnd) PostMessageW(g_hwnd, WM_APP_DONE, 0, 0);

    // 打开浏览器（失败也无所谓，用户自己复制）
    ShellExecuteW(nullptr, L"open", g_msUrl.c_str(), nullptr, nullptr, SW_SHOWNORMAL);

    // 2) 轮询令牌
    json tk;
    bool got = false;
    int waited = 0;
    while (waited < expires) {
        // ★ 分片睡眠：原来一次 Sleep(interval*1000)，取消/退出要等好几秒
        for (int s = 0; s < interval * 10; ++s) {
            if (g_appClosing.load()) { g_msState = 4; g_msMsg = L"已取消登录"; return; }
            if (g_msCancel.load())    { g_msState = 4; g_msMsg = L"已取消登录"; return; }
            std::this_thread::sleep_for(std::chrono::milliseconds(100));
        }
        waited += interval;
        std::string tb = "grant_type=urn:ietf:params:oauth:grant-type:device_code"
                         "&client_id=" + g_cfg.msClientId +
                         "&device_code=" + deviceCode;
        json r; std::string e2;
        if (!PostJson((liveMode ? liveTok : (v2base + "/token")), tb, "application/x-www-form-urlencoded", r, e2)) continue;
        if (r.contains("access_token")) { tk = r; got = true; break; }
        std::string er = r.value("error", std::string());
        if (er.empty() || er == "authorization_pending" || er == "slow_down") continue;
        g_msState = 4;
        g_msMsg = L"登录被拒绝：" + U8ToW(r.value("error_description", er));
        if (g_hwnd) PostMessageW(g_hwnd, WM_APP_DONE, 0, 0);
        return;
    }
    if (!got) {
        g_msState = 4;
        g_msMsg = L"登录超时，请重新开始";
        if (g_hwnd) PostMessageW(g_hwnd, WM_APP_DONE, 0, 0);
        return;
    }

    std::string msToken = tk.value("access_token", std::string());
    std::string refresh = tk.value("refresh_token", std::string());

    // 3) Xbox Live
    g_msMsg = L"正在登录 Xbox Live…";
    g_msState = 1;
    if (g_hwnd) PostMessageW(g_hwnd, WM_APP_DONE, 0, 0);

    json xblBody = {
        { "Properties", { { "AuthMethod", "RPS" }, { "SiteName", "user.auth.xboxlive.com" },
                          { "RpsTicket", "d=" + msToken } } },
        { "RelyingParty", "http://auth.xboxlive.com" },
        { "TokenType", "JWT" }
    };
    json xbl; std::string e3;
    if (!PostJson("https://user.auth.xboxlive.com/user/authenticate", xblBody.dump(),
                  "application/json", xbl, e3) || !xbl.contains("Token")) {
        g_msState = 4; g_msMsg = L"Xbox Live 登录失败：" + U8ToW(e3);
        if (g_hwnd) PostMessageW(g_hwnd, WM_APP_DONE, 0, 0);
        return;
    }
    std::string xblToken = xbl["Token"].get<std::string>();
    std::string uhs;
    try { uhs = xbl["DisplayClaims"]["xui"][0]["uhs"].get<std::string>(); } catch (...) {}

    // 4) XSTS
    json xstsBody = {
        { "Properties", { { "SandboxId", "RETAIL" }, { "UserTokens", json::array({ xblToken }) } } },
        { "RelyingParty", "rp://api.minecraftservices.com/" },
        { "TokenType", "JWT" }
    };
    json xsts; std::string e4;
    if (!PostJson("https://xsts.auth.xboxlive.com/xsts/authorize", xstsBody.dump(),
                  "application/json", xsts, e4) || !xsts.contains("Token")) {
        g_msState = 4;
        g_msMsg = L"XSTS 授权失败（账号可能未购买 Minecraft）";
        if (g_hwnd) PostMessageW(g_hwnd, WM_APP_DONE, 0, 0);
        return;
    }
    std::string xstsToken = xsts["Token"].get<std::string>();
    try { uhs = xsts["DisplayClaims"]["xui"][0]["uhs"].get<std::string>(); } catch (...) {}

    // 5) 换 Minecraft 令牌
    g_msMsg = L"正在获取 Minecraft 令牌…";
    if (g_hwnd) PostMessageW(g_hwnd, WM_APP_DONE, 0, 0);

    json mcBody = { { "identityToken", "XBL3.0 x=" + uhs + ";" + xstsToken } };
    json mc; std::string e5;
    if (!PostJson("https://api.minecraftservices.com/authentication/login_with_xbox",
                  mcBody.dump(), "application/json", mc, e5) || !mc.contains("access_token")) {
        g_msState = 4; g_msMsg = L"获取 Minecraft 令牌失败：" + U8ToW(e5);
        if (g_hwnd) PostMessageW(g_hwnd, WM_APP_DONE, 0, 0);
        return;
    }
    std::string mcToken = mc["access_token"].get<std::string>();

    // 6) 拉档案
    std::vector<unsigned char> d6; std::string e6;
    json prof;
    {
        std::string hdr = "application/json\r\nAuthorization: Bearer " + mcToken;
        if (HttpRequest("https://api.minecraftservices.com/minecraft/profile", "GET", "", hdr, d6, e6)
            && !d6.empty()) {
            prof = json::parse(std::string(d6.begin(), d6.end()), nullptr, false);
        }
    }
    if (!prof.is_object() || !prof.contains("id")) {
        g_msState = 4; g_msMsg = L"该账号没有 Minecraft: Java 版";
        if (g_hwnd) PostMessageW(g_hwnd, WM_APP_DONE, 0, 0);
        return;
    }
    std::string uuid = prof.value("id", std::string());
    std::string name = prof.value("name", std::string());

    // 7) 存账户
    int idx = UpsertAccount("microsoft", name, "", mcToken, uuid);
    if (idx >= 0 && idx < (int)g_cfg.accounts.size()) g_cfg.accounts[idx].refresh = refresh;
    g_cfg.activeAcc = idx;
    g_cfg.authType  = "microsoft";
    g_cfg.authName  = name;
    g_cfg.authUuid  = uuid;
    g_cfg.authToken = mcToken;
    SaveConfig();

    g_msState = 3;
    g_msMsg = L"登录成功：" + U8ToW(name);
    if (g_hwnd) PostMessageW(g_hwnd, WM_APP_DONE, 0, 0);
}

// ---------------- AddDirCand ----------------
// ★ 先看驱动器类型：U 盘 / 光驱上的 is_directory 探测会卡几秒到几十秒。
//   原来每个候选要探三次（MC / Games / .minecraft），一次点击就能冻住界面。
static bool DriveIsQuick(const std::wstring& drv) {
    if (drv.size() < 2 || drv[1] != L':') return true;
    std::wstring root = drv.substr(0, 2) + L"\\";
    UINT t = GetDriveTypeW(root.c_str());
    return (t == DRIVE_FIXED || t == DRIVE_REMOTE);
}

static void AddDirCand(const fs::path& p) {
    if (!DriveIsQuick(p.root_name().wstring())) return;
    std::error_code ec;
    if (!fs::is_directory(p / L"versions", ec)) return;
    std::string s = WToU8(p.wstring());
    for (auto& c : g_dirCands) if (c.path == s) return;
    g_dirCands.push_back({ s, s });
}

// ---------------- RefreshDirCands ----------------
void RefreshDirCands() {
    g_dirCands.clear();
    wchar_t appdata[MAX_PATH] = {0}, profile[MAX_PATH] = {0};
    SHGetFolderPathW(nullptr, CSIDL_APPDATA, nullptr, 0, appdata);
    SHGetFolderPathW(nullptr, CSIDL_PROFILE, nullptr, 0, profile);

    if (!g_cfg.gameDir.empty()) AddDirCand(GameDirPath());
    AddDirCand(fs::path(appdata) / L".minecraft");
    AddDirCand(fs::path(profile) / L".minecraft");
    for (const wchar_t* drv : { L"C:", L"D:", L"E:" }) {
        AddDirCand(fs::path(std::wstring(drv) + L"\\MC\\.minecraft"));
        AddDirCand(fs::path(std::wstring(drv) + L"\\Games\\.minecraft"));
        AddDirCand(fs::path(std::wstring(drv) + L"\\.minecraft"));
    }
}

// ---------------- JavaVersionOf ----------------
std::string JavaVersionOf(const fs::path& javaw) {
    fs::path home = javaw.parent_path().parent_path();
    std::ifstream f{ home / L"release" };
    if (!f) return "";
    std::string line;
    while (std::getline(f, line)) {
        size_t p = line.find("JAVA_VERSION=");
        if (p == std::string::npos) continue;
        std::string v = line.substr(p + 13);
        if (!v.empty() && v.front() == '"') v.erase(v.begin());
        if (!v.empty() && v.back() == '"') v.pop_back();
        if (v.rfind("1.", 0) == 0 && v.size() > 2) return std::string(1, v[2]); // 1.8.0 -> 8
        size_t dot = v.find('.');
        return (dot == std::string::npos) ? v : v.substr(0, dot);
    }
    return "";
}

// ---------------- AddJavaCand ----------------
static void AddJavaCand(const fs::path& javaw) {
    if (!FileExists(javaw)) return;
    std::string s = WToU8(javaw.wstring());
    for (auto& c : g_javaCands) if (c.path == s) return;
    std::string v = JavaVersionOf(javaw);
    g_javaCands.push_back({ s, v.empty() ? "版本未知" : ("Java " + v) });
}

// ---------------- RefreshJavaCands ----------------
void RefreshJavaCands() {
    g_javaCands.clear();

    wchar_t buf[32767];
    if (GetEnvironmentVariableW(L"JAVA_HOME", buf, 32767))
        AddJavaCand(fs::path(buf) / L"bin" / L"javaw.exe");

    wchar_t appdata[MAX_PATH] = {0};
    if (SUCCEEDED(SHGetFolderPathW(nullptr, CSIDL_APPDATA, nullptr, 0, appdata))) {
        fs::path hm = fs::path(appdata) / L".hmcl" / L"java" / L"windows-x86_64";
        std::error_code ec;
        if (DirExists(hm))
            for (auto& e : fs::directory_iterator(hm, ec))
                AddJavaCand(e.path() / L"bin" / L"javaw.exe");
    }

    // ★ 常见 Java 安装位置（C/D 盘都试，不再写死具体目录）
    for (const wchar_t* root : {
             L"C:\\Program Files\\Java", L"C:\\Program Files (x86)\\Java",
             L"C:\\Program Files\\Eclipse Adoptium", L"C:\\Program Files\\Microsoft\\jdk",
             L"D:\\Program Files\\Java", L"D:\\Java",
             L"C:\\Program Files\\Zulu", L"C:\\Program Files\\BellSoft" }) {
        std::error_code ec;
        if (!DirExists(root)) continue;
        for (auto& e : fs::directory_iterator(root, ec))
            AddJavaCand(e.path() / L"bin" / L"javaw.exe");
    }

    {
        std::error_code ec;
        // 从游戏目录推导：<gameDir>/../Microsoft（PCL/HMCL 的常见布局）
        fs::path ms;
        if (!g_cfg.gameDir.empty()) {
            fs::path gd = GameDirPath();
            if (!gd.empty()) ms = gd.parent_path() / L"Microsoft";
        }
        if (DirExists(ms))
            for (auto& e : fs::directory_iterator(ms, ec))
                AddJavaCand(e.path() / L"bin" / L"javaw.exe");
    }
}

// ---------------- ReadJavaMajorFromJson ----------------
static int ReadJavaMajorFromJson(const fs::path& p) {
    std::ifstream f{ p };
    if (!f) return 0;
    std::stringstream ss; ss << f.rdbuf();
    std::string s = ss.str();
    std::regex re("\"majorVersion\"\\s*:\\s*(\\d+)");
    std::smatch m;
    if (std::regex_search(s, m, re)) {
        try { return std::stoi(m[1].str()); } catch (...) { return 0; }
    }
    return 0;
}

// ---------------- RequiredJavaMajor ----------------
int RequiredJavaMajor(const std::string& id) {
    fs::path base = GameDirPath() / L"versions" / fs::u8path(id);
    fs::path j1 = base / fs::u8path(id + ".json");

    int m = ReadJavaMajorFromJson(j1);
    if (m > 0) return m;

    // 顺着 inheritsFrom 找一层
    std::ifstream f{ j1 };
    if (f) {
        std::stringstream ss; ss << f.rdbuf();
        std::string s = ss.str();
        std::regex re("\"inheritsFrom\"\\s*:\\s*\"([^\"]+)\"");
        std::smatch mm;
        if (std::regex_search(s, mm, re)) {
            std::string parent = mm[1].str();
            int pm = ReadJavaMajorFromJson(base / fs::u8path(parent + ".json"));
            if (pm > 0) return pm;
        }
    }

    // 兜底：按版本号猜
    std::regex vre("1\\.(\\d+)(?:\\.(\\d+))?");
    std::smatch vm;
    if (std::regex_search(id, vm, vre)) {
        int minor = 0, patch = 0;
        try { minor = std::stoi(vm[1].str()); } catch (...) { return 0; }
        if (vm[2].matched) { try { patch = std::stoi(vm[2].str()); } catch (...) {} }
        if (minor > 20 || (minor == 20 && patch >= 5)) return 21;
        if (minor >= 18) return 17;
        if (minor == 17) return 17;
        return 8;
    }
    return 0;
}

// ---------------- PickJavaFor ----------------
std::string PickJavaFor(int need) {
    if (g_javaCands.empty()) RefreshJavaCands();
    std::string best;
    int bestVer = 9999;
    for (auto& c : g_javaCands) {
        std::string v = JavaVersionOf(fs::u8path(c.path));
        if (v.empty()) continue;
        int iv = 0;
        try { iv = std::stoi(v); } catch (...) { continue; }
        if (iv >= need && iv < bestVer) { bestVer = iv; best = c.path; }
    }
    return best;
}

// ---------------- FetchManifestThread ----------------
// ---------------- 内置版本清单已移除（一律走网络拉取）----------------
static void SeedBuiltinVersions(std::vector<McVer>& out) { out.clear(); }

// ---------------- CurseForge API Key（加密存储，防直接反编译）----------------
// 密文用 XOR + Base64 混淆，明文不在二进制里出现
static std::string CfApiKeyDecrypt() {
    // 加密后的 Base64 串（原文：CurseForge 控制台申请的个人 Key）
    static const char* kEnc =
        "fg3wCNYkry8McfAZjFXlO25ZpVWyJ+k/EHf7Z4Ik7yAJfdp+qGPDLA1b3k3Wc7shO3PBaZNFvzsICKJZ";
    static const unsigned char kMask[8] = { 0x5A, 0x3F, 0x91, 0x2C, 0xE7, 0x14, 0x8B, 0x6D };

    // Base64 解码
    auto b64v = [](char c) -> int {
        if (c >= 'A' && c <= 'Z') return c - 'A';
        if (c >= 'a' && c <= 'z') return c - 'a' + 26;
        if (c >= '0' && c <= '9') return c - '0' + 52;
        if (c == '+') return 62;
        if (c == '/') return 63;
        return -1;
    };

    std::vector<unsigned char> bin;
    int buf = 0, bits = 0;
    for (const char* p = kEnc; *p; ++p) {
        int v = b64v(*p);
        if (v < 0) continue;
        buf = (buf << 6) | v;
        bits += 6;
        if (bits >= 8) {
            bits -= 8;
            bin.push_back((unsigned char)((buf >> bits) & 0xFF));
        }
    }

    // XOR 还原
    std::string out;
    out.reserve(bin.size());
    for (size_t i = 0; i < bin.size(); ++i)
        out.push_back((char)(bin[i] ^ kMask[i % 8]));
    return out;
}

// ---------------- 版本清单磁盘缓存 ----------------
// 清单几乎不变，缓存 6 小时，下次启动立刻有内容（不联网）
static fs::path ManifestCachePath() {
    if (g_dataDir.empty()) return fs::path();
    return fs::u8path(g_dataDir) / L"versions_cache.json";
}

static bool LoadManifestCache(std::vector<McVer>& out) {
    fs::path p = ManifestCachePath();
    if (p.empty() || !FileExists(p)) return false;
    // 超过 6 小时视为过期（但仍先用着，后台会刷新）
    std::error_code ec;
    auto t = fs::last_write_time(p, ec);
    if (ec) return false;
    try {
        std::ifstream f(p, std::ios::binary);
        std::string s((std::istreambuf_iterator<char>(f)), std::istreambuf_iterator<char>());
        json j = json::parse(s, nullptr, false);
        if (!j.is_array()) return false;
        out.clear();
        for (auto& v : j) {
            if (!v.is_object()) continue;
            McVer m;
            m.id   = v.value("id", std::string());
            m.type = v.value("type", std::string());
            m.url  = v.value("url", std::string());
            m.date = v.value("date", std::string());
            if (!m.id.empty()) out.push_back(std::move(m));
        }
        return !out.empty();
    } catch (...) { return false; }
}

static void SaveManifestCache(const std::vector<McVer>& vers) {
    if (vers.empty()) return;
    fs::path p = ManifestCachePath();
    if (p.empty()) return;
    try {
        fs::create_directories(p.parent_path());
        json j = json::array();
        for (auto& v : vers) {
            json o;
            o["id"]   = v.id;
            o["type"] = v.type;
            o["url"]  = v.url;
            o["date"] = v.date;
            j.push_back(std::move(o));
        }
        std::ofstream f(p, std::ios::binary | std::ios::trunc);
        f << j.dump();
    } catch (...) {}
}

void FetchManifestThread() {
    g_mcVersState = 1;
    std::vector<unsigned char> data;
    std::string err;
    // ★ 镜像优先：官方源在国内常需 7 秒以上，BMCLAPI 通常 1 秒内
    const char* kManifestUrls[] = {
        "https://bmclapi2.bangbang93.com/mc/game/version_manifest_v2.json",
        "https://piston-meta.mojang.com/mc/game/version_manifest_v2.json",
    };
    g_mcVersProg = 10;
    bool ok = false;

    // ★ 进度爬升线程：请求期间每 100ms +1%，让百分比持续可见地动
    // 用 shared_ptr 保证线程持有期间变量不会被销毁（detach 后生命周期独立）
    auto fetchDone = std::make_shared<std::atomic<bool>>(false);
    g_mcVersProg = 12;
    std::thread([fetchDone]() {
        while (!fetchDone->load()) {
            std::this_thread::sleep_for(std::chrono::milliseconds(100));
            if (fetchDone->load()) break;
            int cur = g_mcVersProg.load();
            if (cur < 68) g_mcVersProg = cur + 1;
        }
    }).detach();
    // ★ 并发竞速：两个源同时请求，谁先成功用谁
    {
        struct Slot { std::vector<unsigned char> data; std::atomic<int> done{ 0 }; };
        auto slots = std::make_shared<std::vector<std::shared_ptr<Slot>>>();
        for (size_t i = 0; i < sizeof(kManifestUrls)/sizeof(kManifestUrls[0]); ++i)
            slots->push_back(std::make_shared<Slot>());
        for (size_t i = 0; i < slots->size(); ++i) {
            auto s = (*slots)[i];
            std::string u = kManifestUrls[i];
            std::thread([s, u]() {
                std::vector<unsigned char> d; std::string e;
                if (HttpRequest(u, "GET", "", "", d, e) && !d.empty()) {
                    s->data = std::move(d); s->done = 1;
                } else s->done = 2;
            }).detach();
        }
        int waited = 0;
        while (waited < 30000) {
            for (auto& s : *slots) if (s->done.load() == 1) { data = s->data; ok = true; break; }
            if (ok) break;
            if (g_appClosing.load()) { *fetchDone = true; return; }
            bool allDone = true;
            for (auto& s : *slots) if (s->done.load() == 0) { allDone = false; break; }
            if (allDone) break;
            std::this_thread::sleep_for(std::chrono::milliseconds(20));
            waited += 20;
        }
    }
    *fetchDone = true;
    if (ok && !data.empty()) {
        g_mcVersProg = 70;
    Log("[进度-版本] = 70");
        std::string body(data.begin(), data.end());
        json j = json::parse(body, nullptr, false);
        if (j.is_object() && j.contains("versions") && j["versions"].is_array()) {
            std::vector<McVer> list;
            g_mcVersProg = 80;
    Log("[进度-版本] = 80");
            for (auto& v : j["versions"]) {
                McVer m;
                m.id   = v.value("id", std::string());
                m.type = v.value("type", std::string());
                m.url  = v.value("url", std::string());
                std::string rt = v.value("releaseTime", std::string());
                if (rt.size() >= 10) m.date = rt.substr(0, 10);
                if (!m.id.empty() && !m.url.empty()) list.push_back(m);
            }
            if (!list.empty()) {
                { std::lock_guard<std::mutex> lk(g_mcVersMutex); g_mcVers = list; }
                SaveManifestCache(list);
                g_mcVersProg = 100;
    Log("[进度-版本] = 100");
                g_mcVersState = 2;
            } else g_mcVersState = 3;
        } else g_mcVersState = 3;
    } else g_mcVersState = 3;
    if (g_hwnd) PostMessageW(g_hwnd, WM_APP_DONE, 0, 0);
}

// ---------------- BuildLaunchPlan ----------------
bool BuildLaunchPlan(const std::string& versionId, LaunchPlan& plan, std::string& error) {
    fs::path mcDir = GameDirPath();

    // 版本隔离：把 gameDir 指向 versions/<id>，让 Forge 用该版本自己的 mods
    std::string gameDirEff = g_cfg.gameDir;
    if (ShouldIsolate(versionId, mcDir)) {
        gameDirEff = WToU8((mcDir / L"versions" / fs::u8path(versionId)).wstring());
    }
    json vj = ResolveVersion(versionId);
    if (!vj.is_object()) { error = "版本 JSON 读取或解析失败"; return false; }

    std::string mainClass = vj.value("mainClass", std::string());
    if (mainClass.empty()) { error = "版本 JSON 里没有 mainClass"; return false; }

    std::string assetIndex = "legacy";
    if (vj.contains("assetIndex") && vj["assetIndex"].is_object())
        assetIndex = vj["assetIndex"].value("id", std::string("legacy"));
    else if (vj.contains("assets") && vj["assets"].is_string())
        assetIndex = vj["assets"].get<std::string>();

    fs::path nativesDir = mcDir / L"versions" / fs::u8path(versionId) / L"natives";
    {
        std::error_code ecd;
        fs::create_directories(nativesDir, ecd);
        if (ecd) {
            error = "无法创建 natives 目录（权限不足？）：" + ecd.message();
            return false;
        }
    }

    fs::path libRoot = mcDir / L"libraries";
    std::vector<std::string> classpath;
    std::vector<fs::path> nativeJars;

    if (vj.contains("libraries") && vj["libraries"].is_array()) {
        for (auto& lib : vj["libraries"]) {
            if (!lib.is_object()) continue;
            if (lib.contains("rules") && !RulesAllow(lib["rules"])) continue;
            std::string name = lib.value("name", std::string());
            if (name.empty()) continue;

            if (lib.contains("natives") && lib["natives"].is_object()) {
                std::string cls;
                if (lib["natives"].contains("windows") && lib["natives"]["windows"].is_string())
                    cls = ReplaceAll(lib["natives"]["windows"].get<std::string>(), "${arch}", "64");
                if (!cls.empty()) {
                    fs::path p = MavenPath(libRoot, name, cls);
                    if (!p.empty() && FileExists(p)) nativeJars.push_back(p);
                }
                continue;
            }

            fs::path full;
            if (lib.contains("downloads") && lib["downloads"].is_object() &&
                lib["downloads"].contains("artifact") && lib["downloads"]["artifact"].is_object()) {
                std::string rel = lib["downloads"]["artifact"].value("path", std::string());
                if (!rel.empty()) full = libRoot / fs::u8path(rel);
            }
            if (full.empty()) full = MavenPath(libRoot, name);
            if (!full.empty() && FileExists(full)) classpath.push_back(WToU8(full.wstring()));
        }
    }

    fs::path clientJar = mcDir / L"versions" / fs::u8path(versionId) / fs::u8path(versionId + ".jar");
    if (FileExists(clientJar)) classpath.push_back(WToU8(clientJar.wstring()));
    if (classpath.empty()) { error = "classpath 为空，可能缺少 libraries"; return false; }

    if (!nativeJars.empty()) {
        std::error_code ec;
        fs::remove_all(nativesDir, ec);
        {
        std::error_code ecd;
        fs::create_directories(nativesDir, ecd);
        if (ecd) {
            error = "无法创建 natives 目录（权限不足？）：" + ecd.message();
            return false;
        }
    }
        for (auto& nj : nativeJars) ExtractZip(nj, nativesDir);
    }

    std::string cp;
    for (size_t i = 0; i < classpath.size(); ++i) { if (i) cp += ";"; cp += classpath[i]; }

    // 账号信息：第三方优先
    bool msAcc = (g_cfg.authType == "microsoft" && !g_cfg.authToken.empty() && !g_cfg.authUuid.empty());
    bool thirdParty = (!msAcc && g_cfg.authType == "thirdparty" && !g_cfg.authToken.empty());
    std::string userName = msAcc ? g_cfg.authName : (thirdParty ? g_cfg.authName : g_cfg.playerName);
    std::string userUuid = msAcc ? g_cfg.authUuid : (thirdParty ? g_cfg.authUuid : OfflineUUID(g_cfg.playerName));
    std::string userToken = msAcc ? g_cfg.authToken : (thirdParty ? g_cfg.authToken : "0");
    std::string userType = msAcc ? "msa" : (thirdParty ? "mojang" : "offline");
    std::map<std::string, std::string> ph;
    ph["auth_player_name"]   = userName;
    ph["version_name"]       = versionId;
    ph["game_directory"]     = gameDirEff;
    ph["assets_root"]        = WToU8((mcDir / L"assets").wstring());
    ph["assets_index_name"]  = assetIndex;
    ph["auth_uuid"]          = userUuid;
    ph["auth_access_token"]  = userToken;
    ph["auth_session"]       = thirdParty ? ("token:" + userToken + ":" + userUuid) : "0";
    ph["user_type"]          = userType;
    ph["version_type"]       = vj.value("type", std::string("release"));
    ph["user_properties"]    = "{}";
    ph["natives_directory"]  = WToU8(nativesDir.wstring());
    ph["launcher_name"]      = "ReignLaunch";
    ph["launcher_version"]   = "1.1";
    ph["classpath"]          = cp;
    ph["classpath_separator"]= ";";
    ph["library_directory"]  = WToU8(libRoot.wstring());
    ph["clientid"]           = "0";
    ph["auth_xuid"]          = "0";
    ph["primary_jar"]        = versionId + ".jar";
    ph["primary_jar_name"]   = versionId + ".jar";

    auto sub = [&](const std::string& in) {
        std::string out = in;
        for (auto& kv : ph) out = ReplaceAll(out, "${" + kv.first + "}", kv.second);
        return out;
    };

    std::vector<std::string> jvmArgs, gameArgs;

    // 用户自定义参数（按空格拆分，支持带引号）
    auto splitArgs = [](const std::string& s) {
        std::vector<std::string> out;
        std::string cur; bool q = false;
        for (char c : s) {
            if (c == '"') { q = !q; continue; }
            if (c == ' ' && !q) { if (!cur.empty()) { out.push_back(cur); cur.clear(); } }
            else cur.push_back(c);
        }
        if (!cur.empty()) out.push_back(cur);
        return out;
    };
    if (vj.contains("arguments") && vj["arguments"].is_object()) {
        auto pushArg = [&](std::vector<std::string>& out, const std::string& raw) {
            std::string s = sub(raw);
            if (s.find("${") != std::string::npos) return;
            out.push_back(s);
        };
        auto collect = [&](const char* key, std::vector<std::string>& out) {
            if (!vj["arguments"].contains(key)) return;
            const json& arr = vj["arguments"][key];
            if (!arr.is_array()) return;
            for (auto& a : arr) {
                if (a.is_string()) pushArg(out, a.get<std::string>());
                else if (a.is_object()) {
                    if (a.contains("rules") && !RulesAllow(a["rules"])) continue;
                    if (!a.contains("value")) continue;
                    const json& val = a["value"];
                    if (val.is_string()) pushArg(out, val.get<std::string>());
                    else if (val.is_array())
                        for (auto& v : val) if (v.is_string()) pushArg(out, v.get<std::string>());
                }
            }
        };
        collect("jvm", jvmArgs);
        collect("game", gameArgs);
    } else if (vj.contains("minecraftArguments")) {
        gameArgs = SplitArgs(vj["minecraftArguments"].get<std::string>());
        for (auto& a : gameArgs) a = sub(a);
    }

    std::string javaExe = EffectiveJavaExe();

    std::wstring cmd = L"\"" + U8ToW(javaExe) + L"\"";
    cmd += L" -Xmx" + std::to_wstring(plan.maxMem) + L"M";

    // 第三方登录：authlib-injector
    if (thirdParty) {
        if (g_cfg.authlibPath.empty() || !FileExists(fs::u8path(g_cfg.authlibPath))) {
            error = "第三方登录需要 authlib-injector.jar，但没找到";
            return false;
        }
        cmd += L" -javaagent:\"" + U8ToW(g_cfg.authlibPath) + L"\"=" + U8ToW(g_cfg.authServer);
    }

    for (auto& a : splitArgs(g_cfg.extraJvm)) cmd += L" " + U8ToW(QuoteIfNeeded(a));
    for (auto& a : jvmArgs) cmd += L" " + U8ToW(QuoteIfNeeded(a));
    cmd += L" -cp \"" + U8ToW(cp) + L"\"";
    cmd += L" " + U8ToW(mainClass);
    for (auto& a : splitArgs(g_cfg.extraGame)) cmd += L" " + U8ToW(QuoteIfNeeded(a));
    if (g_cfg.winMode == 2) {
        cmd += L" --fullscreen";
    } else if (g_cfg.winMode == 1) {
        // 最大化：按桌面工作区尺寸开窗（减去任务栏）
        RECT wa{};
        if (SystemParametersInfoW(SPI_GETWORKAREA, 0, &wa, 0)) {
            int w = wa.right - wa.left, hh = wa.bottom - wa.top;
            cmd += L" --width " + std::to_wstring(w) + L" --height " + std::to_wstring(hh);
        }
    }
    for (auto& a : gameArgs) cmd += L" " + U8ToW(QuoteIfNeeded(a));

    plan.commandLine = cmd;
    plan.workDir = U8ToW(gameDirEff);
    plan.javaPath = U8ToW(javaExe);
    return true;
}

// ---------------- InstallVersionThread ----------------
void InstallVersionThread(std::string id, std::string url, std::string instName) {
    // instName 非空时，装到 versions/<instName>/（用户自定义文件夹名）
    if (instName.empty()) instName = id;
    bool custom = (instName != id);
    g_dlBusy = true;
    g_progState = 1;
    g_progCur = 0;
    g_progTotal = 0;
    SetStatus(L"正在下载版本 JSON…");

    g_progTotal = 1;
    g_progCur = 0;

    fs::path dir = GameDirPath() / L"versions" / fs::u8path(instName);
    std::error_code ec;
    fs::create_directories(dir, ec);
    fs::path jf = dir / fs::u8path(instName + ".json");
    fs::path jfTmp = dir / fs::u8path(instName + ".json.tmp");

    std::string err;
    if (!DownloadFile(url, jfTmp, err)) {
        SetStatus(L"下载版本 JSON 失败：" + U8ToW(err));
        if (g_hwnd) PostMessageW(g_hwnd, WM_APP_ERROR, 0, 0);
        return;
    }

    if (!custom) {
        fs::rename(jfTmp, jf, ec);
        if (ec) { ec.clear(); fs::copy_file(jfTmp, jf, fs::copy_options::overwrite_existing, ec); fs::remove(jfTmp, ec); }
    } else {
        // ★ 自定义名：改写 JSON 的 id / inheritsFrom，让它自己成为独立实例
        std::string body;
        { std::ifstream f{ jfTmp, std::ios::binary }; std::stringstream ss; ss << f.rdbuf(); body = ss.str(); }
        fs::remove(jfTmp, ec);
        if (body.empty()) {
            SetStatus(L"版本 JSON 为空");
            if (g_hwnd) PostMessageW(g_hwnd, WM_APP_ERROR, 0, 0);
            return;
        }
        json j = json::parse(body, nullptr, false);
        if (!j.is_object()) { SetStatus(L"版本 JSON 解析失败"); if (g_hwnd) PostMessageW(g_hwnd, WM_APP_ERROR, 0, 0); return; }
        j["id"] = instName;
        j["inheritsFrom"] = id;   // 继承官方版本（库/资源从原版拿）
        { std::ofstream f{ jf, std::ios::binary | std::ios::trunc }; f << j.dump(2); }
    }

    SetStatus(L"正在补全文件…");
    DownloadStats st;
    DownloadMissing(instName, st);
    g_progState = 0;
    g_dlBusy = false;
    SetStatus(L"安装完成：" + U8ToW(instName) + L"（下载 " + std::to_wstring(st.downloaded) + L" 个文件）");
    g_needScanVersions = true;
    if (g_hwnd) PostMessageW(g_hwnd, WM_APP_DONE, 0, 0);
}

// ---------------- FetchLoaderVersThread ----------------
void FetchLoaderVersThread(int kind, int gen) {
    if (gen != g_ldGen.load()) return;
    g_ldVersState = 1;
    g_ldSel = -1;

    std::string mc = g_dlDetailMc;
    std::string url;
    if (kind == 5) {
        url = "https://api.modrinth.com/v2/project/fabric-api/version?game_versions=[%22" + mc + "%22]&loaders=[%22fabric%22]";
    } else if (kind == 6) {
        url = "https://api.modrinth.com/v2/project/qsl/version?game_versions=[%22" + mc + "%22]&loaders=[%22quilt%22]";
    } else if (kind == 1) url = "https://bmclapi2.bangbang93.com/fabric-meta/v2/versions/loader/" + mc;
    else if (kind == 2) url = "https://meta.quiltmc.org/v3/versions/loader/" + mc;
    else if (kind == 3) url = "https://bmclapi2.bangbang93.com/forge/minecraft/" + mc;
    else if (kind == 4) url = "https://bmclapi2.bangbang93.com/neoforge/list/" + mc;
    else { g_ldVersState = 2; if (g_hwnd) PostMessageW(g_hwnd, WM_APP_DONE, 0, 0); return; }

    std::vector<unsigned char> d;
    std::string e;
    if (!HttpRequest(url, "GET", "", "", d, e)) {
        g_ldVersState = 3;
        if (g_hwnd) PostMessageW(g_hwnd, WM_APP_DONE, 0, 0);
        return;
    }
    std::vector<std::string> vers, files;
    json j = json::parse(std::string(d.begin(), d.end()), nullptr, false);
    if (j.is_array()) {
        for (auto& x : j) {
            std::string v;
            if (kind == 5 || kind == 6) {
                std::string v = x.value("version_number", x.value("name", std::string()));
                std::string fu, fn;
                if (x.contains("files") && x["files"].is_array() && !x["files"].empty()) {
                    fu = x["files"][0].value("url", std::string());
                    fn = x["files"][0].value("filename", std::string());
                }
                if (!v.empty()) { vers.push_back(v); files.push_back(fu + "\n" + fn); }
                continue;
            }
            if (kind == 1 || kind == 2) v = x["loader"].value("version", std::string());
            else v = x.value("version", std::string());
            if (!v.empty()) vers.push_back(v);
        }
    }
    if (gen != g_ldGen.load()) return;   // 期间切换过加载器，丢弃本次结果
    g_ldVers  = vers;
    g_ldFiles = files;
    g_ldVersState = 2;
    if (g_hwnd) PostMessageW(g_hwnd, WM_APP_DONE, 0, 0);
}

// ---------------- IsAprilFools ----------------
static bool IsAprilFools(const McVer& v) {
    if (v.type == "release") return false;   // 正式版不算愚人节
    if (v.date.size() >= 10 && v.date.substr(5, 2) == "04" && v.date.substr(8, 2) == "01") return true;
    static const char* ids[] = { "15w14a", "1.rv-pre1", "2.0", "3D Shareware v1.34",
                                 "20w14infinite", "22w13oneblockatatime", "23w13a_or_b" };
    for (auto id : ids) if (v.id == id) return true;
    return false;
}

// ---------------- RebuildDlView ----------------
static void RebuildDlView() {
    // 锁内拷贝快照，锁外遍历
    std::vector<McVer> snapshot;
    {
        std::lock_guard<std::mutex> lk(g_mcVersMutex);
        snapshot = g_mcVers;
    }

    g_dlView.clear();
    std::wstring kw;
    {
        wchar_t buf[256] = { 0 };
        if (g_hEdSearch) GetWindowTextW(g_hEdSearch, buf, 256);
        kw = buf;
        for (auto& c : kw) c = (wchar_t)towlower(c);
    }

    for (size_t i = 0; i < snapshot.size(); ++i) {
        const McVer& v = snapshot[i];
        bool april = IsAprilFools(v);
        bool isRelease = (v.type == "release");
        bool isSnap    = (v.type == "snapshot");
        bool isOld     = (v.type == "old_beta" || v.type == "old_alpha");

        bool pass = false;
        switch (g_dlFilter) {
        case 0: pass = isRelease; break;
        case 1: pass = (isSnap && !april); break;
        case 2: pass = isOld; break;
        case 3: pass = april; break;
        default: pass = true; break;      // 4 = 所有版本
        }
        if (!pass) continue;

        if (!kw.empty()) {
            std::wstring idw = U8ToW(v.id);
            for (auto& c : idw) c = (wchar_t)towlower(c);
            if (idw.find(kw) == std::wstring::npos) continue;
        }
        g_dlView.push_back((int)i);
    }
    g_listScroll = 0;
    if (g_dlSel >= (int)g_dlView.size()) g_dlSel = -1;
}

// ---------------- HttpGetString ----------------
std::string HttpGetString(const std::string& url, std::string& err) {
    std::vector<unsigned char> data;
    if (!HttpRequest(url, "GET", "", "", data, err)) return std::string();
    return std::string(data.begin(), data.end());
}

// ---------------- InstallMetaLoaderThread ----------------
void InstallMetaLoaderThread(std::string mc, bool quilt, std::string wantVer) {
    SetStatus(L"正在获取 " + std::wstring(quilt ? L"Quilt" : L"Fabric") + L" 加载器列表…");

    std::string url = quilt
        ? "https://meta.quiltmc.org/v3/versions/loader/" + mc
        : "https://bmclapi2.bangbang93.com/fabric-meta/v2/versions/loader/" + mc;

    std::string err;
    std::string body = HttpGetString(url, err);
    if (body.empty()) { SetStatus(L"加载器列表获取失败：" + U8ToW(err)); if (g_hwnd) PostMessageW(g_hwnd, WM_APP_DONE, 0, 0); return; }

    json j = json::parse(body, nullptr, false);
    if (!j.is_array() || j.empty()) { SetStatus(L"该版本没有可用的加载器"); if (g_hwnd) PostMessageW(g_hwnd, WM_APP_DONE, 0, 0); return; }

    std::string lv = wantVer;
    if (lv.empty()) lv = j[0]["loader"].value("version", std::string());
    if (lv.empty()) { SetStatus(L"解析加载器版本失败"); if (g_hwnd) PostMessageW(g_hwnd, WM_APP_DONE, 0, 0); return; }

    SetStatus(L"正在获取 profile（" + U8ToW(lv) + L"）…");
    std::string profUrl = quilt
        ? "https://meta.quiltmc.org/v3/versions/loader/" + mc + "/" + lv + "/profile/json"
        : "https://bmclapi2.bangbang93.com/fabric-meta/v2/versions/loader/" + mc + "/" + lv + "/profile/json";
    std::string prof = HttpGetString(profUrl, err);
    if (prof.empty()) { SetStatus(L"profile 获取失败：" + U8ToW(err)); if (g_hwnd) PostMessageW(g_hwnd, WM_APP_DONE, 0, 0); return; }

    json pj = json::parse(prof, nullptr, false);
    std::string vid = pj.value("id", std::string());
    if (vid.empty()) { SetStatus(L"profile 内容异常"); if (g_hwnd) PostMessageW(g_hwnd, WM_APP_DONE, 0, 0); return; }

    fs::path dir = GameDirPath() / L"versions" / fs::u8path(vid);
    std::error_code ec;
    fs::create_directories(dir, ec);
    std::ofstream f{ dir / fs::u8path(vid + ".json"), std::ios::binary | std::ios::trunc };
    f << prof;
    f.close();

    SetStatus(L"正在补全加载器依赖…");
    DownloadStats st;
    DownloadMissing(vid, st);
    g_progState = 0;
    g_dlBusy = false;                      // ★ 移出 if (g_hwnd)
    g_needScanVersions = true;             // ★ 交给 UI 线程扫描
    SetStatus(L"安装完成：" + U8ToW(vid) + L"（下载 " + std::to_wstring(st.downloaded) + L" 个文件）");
    if (g_hwnd) PostMessageW(g_hwnd, WM_APP_DONE, 0, 0);
}
// ---------------- InstallInstallerThread ----------------
void InstallInstallerThread(std::string mc, bool neo, std::string wantVer) {
    std::string listUrl = neo
        ? "https://bmclapi2.bangbang93.com/neoforge/list/" + mc
        : "https://bmclapi2.bangbang93.com/forge/minecraft/" + mc;
    SetStatus(L"正在获取 " + std::wstring(neo ? L"NeoForge" : L"Forge") + L" 版本列表…");

    std::string err;
    std::string body = HttpGetString(listUrl, err);
    if (body.empty()) { SetStatus(L"版本列表获取失败：" + U8ToW(err)); if (g_hwnd) PostMessageW(g_hwnd, WM_APP_DONE, 0, 0); return; }

    json j = json::parse(body, nullptr, false);
    if (!j.is_array() || j.empty()) { SetStatus(L"该版本没有可用的加载器"); if (g_hwnd) PostMessageW(g_hwnd, WM_APP_DONE, 0, 0); return; }

    std::string ver, dlUrl;
    if (!neo) {
        // [{"version":"47.4.23","mcversion":"1.20.1",...}]
        for (auto& v : j) {
            std::string vv = v.value("version", std::string());
            std::string branch = v.value("branch", std::string());
            if (vv.empty()) continue;
            if (ver.empty() || branch == "recommended") ver = vv;
        }
        if (ver.empty()) { SetStatus(L"未找到 Forge 版本"); if (g_hwnd) PostMessageW(g_hwnd, WM_APP_DONE, 0, 0); return; }
        std::string full = mc + "-" + ver;
        dlUrl = "https://bmclapi2.bangbang93.com/maven/net/minecraftforge/forge/" + full +
                "/forge-" + full + "-installer.jar";
    } else {
        for (auto& v : j) {
            std::string vv = v.value("version", std::string());
            if (!vv.empty()) { ver = vv; break; }
        }
        if (ver.empty()) { SetStatus(L"未找到 NeoForge 版本"); if (g_hwnd) PostMessageW(g_hwnd, WM_APP_DONE, 0, 0); return; }
        dlUrl = "https://bmclapi2.bangbang93.com/maven/net/neoforged/neoforge/" + ver +
                "/neoforge-" + ver + "-installer.jar";
    }

    wchar_t tmp[MAX_PATH] = { 0 };
    GetTempPathW(MAX_PATH, tmp);
    fs::path jar = fs::path(tmp) / L"reignlaunch_installer.jar";

    SetStatus(L"正在下载安装器 " + U8ToW(ver) + L"…");
    std::string e2;
    if (!DownloadFile(dlUrl, jar, e2)) {
        SetStatus(L"安装器下载失败：" + U8ToW(e2));
        RebuildDlView();
    if (g_hwnd) PostMessageW(g_hwnd, WM_APP_DONE, 0, 0);
        return;
    }

    SetStatus(L"正在运行安装器（可能需要几分钟）…");
    std::string javaExe = EffectiveJavaExe();
    std::wstring cmd = L"\"" + U8ToW(javaExe) + L"\" -jar \"" + jar.wstring() + L"\" --installClient \"" +
                       U8ToW(g_cfg.gameDir) + L"\"";
    std::vector<wchar_t> cmdBuf(cmd.begin(), cmd.end());
    cmdBuf.push_back(0);

    STARTUPINFOW si{ sizeof(si) };
    si.dwFlags = STARTF_USESHOWWINDOW;
    si.wShowWindow = SW_HIDE;
    PROCESS_INFORMATION pi{};
    if (!CreateProcessW(nullptr, cmdBuf.data(), nullptr, nullptr, FALSE, CREATE_NO_WINDOW,
                        nullptr, U8ToW(g_cfg.gameDir).c_str(), &si, &pi)) {
        SetStatus(L"安装器启动失败（错误码 " + std::to_wstring(GetLastError()) + L"）");
        RebuildDlView();
    if (g_hwnd) PostMessageW(g_hwnd, WM_APP_DONE, 0, 0);
        return;
    }
    WaitForSingleObject(pi.hProcess, 600000);
    DWORD code = 0;
    GetExitCodeProcess(pi.hProcess, &code);
    CloseHandle(pi.hThread);
    CloseHandle(pi.hProcess);
    { std::error_code ecr; fs::remove(jar, ecr); }

    g_dlBusy = false;                      // ★ 移出 if (g_hwnd)
    g_progState = 0;
    g_needScanVersions = true;             // ★ 交给 UI 线程扫描
    SetStatus((code == 0) ? (L"安装完成：" + U8ToW(ver))
                           : (L"安装器退出码 " + std::to_wstring(code) + L"，请查看日志"));
    if (g_hwnd) PostMessageW(g_hwnd, WM_APP_DONE, 0, 0);
}

// ---------------- InstallModrinthModThread ----------------
// 从 Modrinth 下载一个前置模组（Fabric API / QSL）到指定实例的 mods 目录。
//   slug        Modrinth 项目 slug（"fabric-api" / "qsl"）
//   mcVer       Minecraft 版本（用于筛选适配版本）
//   loaderTag   "fabric" / "quilt"（用于筛选加载器）
//   targetVer   目标实例版本名（决定 mods 目录）
void InstallModrinthModThread(std::string slug, std::string mcVer,
                              std::string loaderTag, std::string targetVer,
                              std::string wantVer) {
    std::string dispName = (slug == "qsl") ? "QSL" : "Fabric API";
    g_dlBusy = true;
    g_dlCancel = false;
    SetStatus(L"正在查找 " + U8ToW(dispName) + L" 的适配版本…");

    std::string err;
    std::string url = "https://api.modrinth.com/v2/project/" + slug +
                      "/version?game_versions=[%22" + mcVer + "%22]&loaders=[%22" +
                      loaderTag + "%22]";

    std::vector<unsigned char> d;
    if (!HttpRequest(url, "GET", "", "", d, err) || d.empty()) {
        SetStatus(L"没有适配此版本（" + U8ToW(mcVer) + L"）的 " + U8ToW(dispName));
        g_dlBusy = false;
        if (g_hwnd) PostMessageW(g_hwnd, WM_APP_DONE, 0, 0);
        return;
    }

    json j = json::parse(std::string(d.begin(), d.end()), nullptr, false);
    if (!j.is_array() || j.empty()) {
        SetStatus(L"没有适配此版本（" + U8ToW(mcVer) + L"）的 " + U8ToW(dispName));
        g_dlBusy = false;
        if (g_hwnd) PostMessageW(g_hwnd, WM_APP_DONE, 0, 0);
        return;
    }

    // ★ 用户在下拉框里指定了配件版本就按它找；否则取第一个（Modrinth 按发布时间倒序）
    const json* vp = nullptr;
    if (!wantVer.empty()) {
        for (auto& x : j) {
            std::string vn = x.value("version_number", x.value("name", std::string()));
            if (vn == wantVer) { vp = &x; break; }
        }
    }
    if (!vp) vp = &j[0];
    const json& v0 = *vp;
    std::string fileUrl, fileName;
    if (v0.contains("files") && v0["files"].is_array() && !v0["files"].empty()) {
        fileUrl  = v0["files"][0].value("url", std::string());
        fileName = v0["files"][0].value("filename", std::string());
    }
    std::string verNum = v0.value("version_number", v0.value("name", std::string()));

    if (fileUrl.empty() || fileName.empty()) {
        SetStatus(L"没有适配此版本（" + U8ToW(mcVer) + L"）的 " + U8ToW(dispName));
        g_dlBusy = false;
        if (g_hwnd) PostMessageW(g_hwnd, WM_APP_DONE, 0, 0);
        return;
    }

    // 确保 mods 目录存在
    fs::path modsDir = ModsDirOf(targetVer);
    std::error_code ec;
    fs::create_directories(modsDir, ec);

    fs::path dest = modsDir / fs::u8path(fileName);
    if (FileExists(dest)) {
        SetStatus(U8ToW(dispName) + L" 已存在：" + U8ToW(fileName));
        g_dlBusy = false;
        if (g_hwnd) PostMessageW(g_hwnd, WM_APP_DONE, 0, 0);
        return;
    }

    SetStatus(L"正在下载 " + U8ToW(dispName) + L" " + U8ToW(verNum) + L"…");
    if (g_hwnd) PostMessageW(g_hwnd, WM_APP_DONE, 0, 0);

    std::string dlErr;
    if (DownloadFile(fileUrl, dest, dlErr)) {
        SetStatus(U8ToW(dispName) + L" 安装完成：" + U8ToW(fileName));
        g_needScanVersions = true;
    } else {
        SetStatus(U8ToW(dispName) + L" 下载失败：" + U8ToW(dlErr));
    }
    g_dlBusy = false;
    if (g_hwnd) PostMessageW(g_hwnd, WM_APP_DONE, 0, 0);
}

// ---------------- CheckModrinthModAvailable ----------------
// 只查询是否有适配版本，不下载（用于详情页显示状态）
bool CheckModrinthModAvailable(const std::string& slug, const std::string& mcVer,
                               const std::string& loaderTag, std::string& outVer) {
    outVer.clear();
    std::string url = "https://api.modrinth.com/v2/project/" + slug +
                      "/version?game_versions=[%22" + mcVer + "%22]&loaders=[%22" +
                      loaderTag + "%22]";
    std::vector<unsigned char> d;
    std::string err;
    if (!HttpRequest(url, "GET", "", "", d, err) || d.empty()) return false;
    json j = json::parse(std::string(d.begin(), d.end()), nullptr, false);
    if (!j.is_array() || j.empty()) return false;
    outVer = j[0].value("version_number", j[0].value("name", std::string()));
    return true;
}

// ---------------- UtcEpoch ----------------
static long long UtcEpoch(int y, int mo, int d, int h, int mi, int se) {
    y -= (mo <= 2);
    long long era = (y >= 0 ? y : y - 399) / 400;
    unsigned yoe = (unsigned)(y - era * 400);
    unsigned doy = (153 * (mo + (mo > 2 ? -3 : 9)) + 2) / 5 + d - 1;
    unsigned doe = yoe * 365 + yoe / 4 - yoe / 100 + doy;
    long long days = era * 146097 + (long long)doe - 719468;
    return days * 86400LL + h * 3600LL + mi * 60LL + se;
}

// ---------------- BuildEpoch ----------------
static long long BuildEpoch() {
    static long long v = -2;
    if (v != -2) return v;
    std::tm tm{};
    std::istringstream ss(std::string(__DATE__) + " " + __TIME__);   // "Nov  3 2026 20:06:05"
    ss >> std::get_time(&tm, "%b %d %Y %H:%M:%S");
    // __DATE__/__TIME__ 是本地时间，用 mktime 转成 UTC 秒
    v = ss.fail() ? 0 : (long long)mktime(&tm);
    return v;
}

// ---------------- ParseIsoTime ----------------
static long long ParseIsoTime(const std::string& s) {
    std::tm tm{};
    std::istringstream ss(s);
    ss >> std::get_time(&tm, "%Y-%m-%dT%H:%M:%S");
    if (ss.fail()) return 0;
    return UtcEpoch(tm.tm_year + 1900, tm.tm_mon + 1, tm.tm_mday,
                    tm.tm_hour, tm.tm_min, tm.tm_sec);
}

// ---------------- TagNewer ----------------
static bool TagNewer(const std::wstring& a, const std::wstring& b) {
    auto parse = [](std::string s) {
        if (!s.empty() && (s[0] == 'v' || s[0] == 'V')) s.erase(s.begin());
        std::vector<int> nums;
        double beta = 0;
        size_t dash = s.find('-');
        std::string mainPart = (dash == std::string::npos) ? s : s.substr(0, dash);
        std::string sub = (dash == std::string::npos) ? "" : s.substr(dash + 1);
        std::string cur;
        for (char c : mainPart) {
            if (c == '.') { if (!cur.empty()) { nums.push_back(atoi(cur.c_str())); cur.clear(); } }
            else cur.push_back(c);
        }
        if (!cur.empty()) nums.push_back(atoi(cur.c_str()));
        size_t bp = sub.find("beta");
        if (bp != std::string::npos) beta = atof(sub.c_str() + bp + 4);
        return std::make_pair(nums, beta);
    };
    auto A = parse(WToU8(a)), B = parse(WToU8(b));
    size_t n = std::max(A.first.size(), B.first.size());
    for (size_t i = 0; i < n; ++i) {
        int x = i < A.first.size() ? A.first[i] : 0;
        int y = i < B.first.size() ? B.first[i] : 0;
        if (x != y) return x > y;
    }
    return A.second > B.second;
}

// ---------------- UpdateThread ----------------
static void UpdateThread(bool interactive) {
    g_updateState = 1;
    std::vector<unsigned char> data;
    std::string err;
    bool ok = HttpRequest("https://api.github.com/repos/ShadowForgekin/ReignLaunch/releases",
                          "GET", "", "", data, err);
    if (ok && !data.empty()) {
        g_mcVersProg = 70;
    Log("[进度-版本] = 70");
        std::string body(data.begin(), data.end());
        json j = json::parse(body, nullptr, false);
        if (j.is_array()) {
            for (auto& r : j) {
                if (!r.is_object() || r.value("draft", false)) continue;
                std::string tag = r.value("tag_name", std::string());
                std::string url;
                std::string updaterUrl;
                if (r.contains("assets") && r["assets"].is_array()) {
                    for (auto& a : r["assets"]) {
                        std::string an = a.value("name", std::string());
                        if (an == "Updater.exe")
                            updaterUrl = a.value("browser_download_url", std::string());
                        if (an == "RL.exe" || an == "ReignLaunch.exe") {
                            url = a.value("browser_download_url", std::string());
                            break;
                        }
                    }
                }
                if (tag.empty() || url.empty()) continue;
                g_newTag = U8ToW(tag);
                g_newUrl = url;
                g_updaterUrl = updaterUrl;   // ★ 记录更新器下载地址
                // 按发布时间判断：比本机编译时间晚即为新版本
                long long pub = ParseIsoTime(r.value("published_at", std::string()));
                bool newer;
                if (tag == WToU8(APP_TAG)) {
                    newer = false;                      // 同一个版本
                } else if (pub > 0) {
                    newer = (pub > BuildEpoch() + 120); // 发布时间晚于本机构建
                } else {
                    newer = TagNewer(g_newTag, APP_TAG); // 兜底：没有时间就比版本号
                }
                g_updateState = newer ? 2 : 3;
                break;
            }
            if (g_updateState == 1) g_updateState = 3;
        } else g_updateState = 4;
    } else {
        g_updateState = 4;
    }
    if (g_hwnd) PostMessageW(g_hwnd, WM_APP_UPD, interactive ? 1 : 0, 0);
}

// ---------------- StartUpdate ----------------
// 用内置下载器（带速度/进度显示）下载新版本，然后自动替换并重启
// ---------------- 把内嵌图标（资源 100）转成 FLTK 图像 ----------------
// 关于页用来显示应用图标（替代原来的 "RL" 文字占位）
static std::shared_ptr<Fl_RGB_Image> GetAppIconImage(int size) {
    static std::mutex mtx;
    static std::map<int, std::shared_ptr<Fl_RGB_Image>> cache;
    {
        std::lock_guard<std::mutex> lk(mtx);
        auto it = cache.find(size);
        if (it != cache.end()) return it->second;
    }

    std::shared_ptr<Fl_RGB_Image> img;
    HICON hi = (HICON)LoadImageW(GetModuleHandleW(nullptr), MAKEINTRESOURCEW(100),
                                 IMAGE_ICON, size, size, LR_DEFAULTCOLOR);
    if (!hi) hi = (HICON)LoadIconW(nullptr, (LPCWSTR)IDI_APPLICATION);
    Log("[图标] hIcon=" + std::to_string((long long)(intptr_t)hi));
    if (hi) {
        BITMAPINFO bmi{};
        bmi.bmiHeader.biSize = sizeof(BITMAPINFOHEADER);
        bmi.bmiHeader.biWidth = size;
        bmi.bmiHeader.biHeight = -size;      // 负 = 自上而下
        bmi.bmiHeader.biPlanes = 1;
        bmi.bmiHeader.biBitCount = 32;
        bmi.bmiHeader.biCompression = BI_RGB;

        void* bits = nullptr;
        HDC hdc = GetDC(nullptr);
        HDC mem = CreateCompatibleDC(hdc);
        HBITMAP dib = CreateDIBSection(hdc, &bmi, DIB_RGB_COLORS, &bits, nullptr, 0);
        if (dib && bits) {
            HBITMAP old = (HBITMAP)SelectObject(mem, dib);
            // 先用深色铺底（图标有透明区）
            RECT rc{ 0, 0, size, size };
            HBRUSH bg = CreateSolidBrush(RGB(30, 32, 37));
            FillRect(mem, &rc, bg);
            DeleteObject(bg);
            DrawIconEx(mem, 0, 0, hi, size, size, 0, nullptr, DI_NORMAL);
            SelectObject(mem, old);

            unsigned char* src = (unsigned char*)bits;
            unsigned char* buf = new unsigned char[size * size * 3];
            for (int i = 0; i < size * size; ++i) {
                buf[i * 3 + 0] = src[i * 4 + 2];   // BGR → RGB
                buf[i * 3 + 1] = src[i * 4 + 1];
                buf[i * 3 + 2] = src[i * 4 + 0];
            }
            img.reset(new Fl_RGB_Image(buf, size, size, 3, size * 3));
            Log("[图标] RGB 图像创建成功 size=" + std::to_string(size));
        }
        if (dib) DeleteObject(dib);
        DeleteDC(mem);
        ReleaseDC(nullptr, hdc);
        DestroyIcon(hi);
    }

    std::lock_guard<std::mutex> lk(mtx);
    if (img) cache[size] = img;
    return img;
}

// ---------------- 释放内嵌的 Updater.exe ----------------
// 资源 ID 102（RCDATA）。解压到临时目录并返回路径，失败返回空。
// Updater 已用 UPX 压缩（约 600 KB），体积可接受，所以选择继续内置。
static fs::path EnsureUpdater() {
    HRSRC hr = FindResourceW(nullptr, MAKEINTRESOURCEW(102), MAKEINTRESOURCEW(10));
    if (!hr) { Log("[更新] 找不到内嵌 Updater 资源"); return fs::path(); }

    DWORD sz = SizeofResource(nullptr, hr);
    HGLOBAL hg = LoadResource(nullptr, hr);
    if (!hg || sz == 0) return fs::path();
    const void* src = LockResource(hg);
    if (!src) return fs::path();

    wchar_t tmp[MAX_PATH] = { 0 };
    GetTempPathW(MAX_PATH, tmp);
    fs::path dst = fs::path(tmp) / L"ReignLaunchUpdater.exe";

    std::error_code ec;
    fs::remove(dst, ec);   // 旧的可能被占用，换个名字
    if (fs::exists(dst)) {
        dst = fs::path(tmp) / (L"ReignLaunchUpdater_" +
                               std::to_wstring(GetTickCount64()) + L".exe");
    }

    {
        std::ofstream f{ dst, std::ios::binary | std::ios::trunc };
        if (!f) { Log("[更新] 无法写入更新器"); return fs::path(); }
        f.write((const char*)src, (std::streamsize)sz);
    }
    if (!fs::exists(dst) || fs::file_size(dst, ec) != sz) {
        Log("[更新] 更新器写入不完整");
        return fs::path();
    }
    Log("[更新] 已释放更新器（" + std::to_string(sz / 1024) + " KB）");
    return dst;
}
// ---------------- StartUpdate ----------------
// 下载交给独立的 Updater.exe：解压它 → 由它等本进程退出 → 显示进度 → 替换
static void StartUpdate() {
    if (g_updating.load()) return;
    if (g_newUrl.empty()) { SetStatus(L"没有可用的下载地址"); return; }

    g_updating = true;
    SetStatus(L"正在准备更新器…");

    fs::path updater = EnsureUpdater();
    if (updater.empty()) {
        g_updating = false;
        SetStatus(L"更新器获取失败（请检查网络后重试）");
        return;
    }

    wchar_t exePath[MAX_PATH] = { 0 };
    GetModuleFileNameW(nullptr, exePath, MAX_PATH);
    std::wstring target = exePath;
    std::wstring url    = U8ToW(g_newUrl);
    std::wstring tag    = g_newTag.empty() ? L"新版本" : g_newTag;

    // 命令行：Updater.exe "<目标exe>" "<url>" "<tag>"
    auto quote = [](const std::wstring& s) {
        return L"\"" + s + L"\"";
    };
    std::wstring args = quote(updater.wstring()) + L" " +
                        quote(target) + L" " +
                        quote(url) + L" " +
                        quote(tag);

    Log("[更新] 启动更新器: " + WToU8(args));

    STARTUPINFOW si{ sizeof(si) };
    PROCESS_INFORMATION pi{};
    std::vector<wchar_t> cmd(args.begin(), args.end());
    cmd.push_back(0);

    BOOL ok = CreateProcessW(updater.c_str(), cmd.data(), nullptr, nullptr, FALSE,
                             0, nullptr, nullptr, &si, &pi);
    if (ok) {
        CloseHandle(pi.hThread);
        CloseHandle(pi.hProcess);
    }

    if (!ok) {
        g_updating = false;
        SetStatus(L"无法启动更新器（错误码 " + std::to_wstring(GetLastError()) + L"）");
        return;
    }

    SetStatus(L"更新器已启动，启动器即将关闭…");
    g_updatePending = true;

    // 立刻退出主程序，把 exe 让给更新器
    Fl::add_timeout(0.8, [](void*) {
        if (Fl::first_window()) Fl::first_window()->hide();
        Fl::flush();
        ExitProcess(0);
    });
}

// ---------------- MixColor ----------------
static COLORREF MixColor(COLORREF a, COLORREF b, double t) {
    if (t < 0) t = 0;
    if (t > 1) t = 1;
    int r = (int)(GetRValue(a) * (1 - t) + GetRValue(b) * t);
    int g = (int)(GetGValue(a) * (1 - t) + GetGValue(b) * t);
    int bl = (int)(GetBValue(a) * (1 - t) + GetBValue(b) * t);
    return RGB(r, g, bl);
}

// ---------------- CurrentLoaderTag ----------------
std::string CurrentLoaderTag() {
    if (g_selVersion < 0 || g_selVersion >= (int)g_versions.size()) return "fabric";
    std::string id = g_versions[g_selVersion];
    for (auto& c : id) c = (char)tolower((unsigned char)c);
    if (id.find("neoforge") != std::string::npos) return "neoforge";
    if (id.find("forge") != std::string::npos)    return "forge";
    if (id.find("quilt") != std::string::npos)    return "quilt";
    return "fabric";
}

// ---------------- CurrentMcVersion ----------------
// 把版本降级成 CurseForge / Modrinth 能识别的稳定版名
// 例："26.4-snapshot-5" → "26.3"（去快照后缀，再从已发布列表找最近）
static std::string NormalizeGameVersion(const std::string& v) {
    if (v.empty()) return v;

    // 1) 先去掉常见后缀：-snapshot-N / -preN / -rcN / -SNAPSHOT
    std::string base = v;
    static const char* kSuffixes[] = { "-snapshot", "-pre", "-rc", "-SNAPSHOT", "-experimental" };
    for (auto sfx : kSuffixes) {
        size_t p = base.find(sfx);
        if (p != std::string::npos) { base = base.substr(0, p); break; }
    }
    // 小心："26.4" 这种已经是干净的

    // 2) 在官方版本清单里找「版本号 <= base」的最近一个正式版
    {
        std::lock_guard<std::mutex> lk(g_mcVersMutex);
        // base 本身就在列表里 → 直接用
        for (auto& x : g_mcVers)
            if (x.id == base && x.type == "release") return base;
    }

    // 3) base 不在官方清单里：说明是更新的快照 → 取清单里第一个 <= base 的正式版
    {
        std::lock_guard<std::mutex> lk(g_mcVersMutex);
        auto parseVer = [](const std::string& s) {
            std::vector<int> parts;
            int cur = 0; bool has = false;
            for (char ch : s) {
                if (ch >= '0' && ch <= '9') { cur = cur * 10 + (ch - '0'); has = true; }
                else if (ch == '.') { if (has) parts.push_back(cur); cur = 0; has = false; }
                else break;
            }
            if (has) parts.push_back(cur);
            return parts;
        };
        auto cmp = [](const std::vector<int>& a, const std::vector<int>& b) {
            size_t n = a.size() > b.size() ? a.size() : b.size();
            for (size_t i = 0; i < n; ++i) {
                int x = i < a.size() ? a[i] : 0;
                int y = i < b.size() ? b[i] : 0;
                if (x != y) return x < y ? -1 : 1;
            }
            return 0;
        };
        std::vector<int> tb = parseVer(base);
        std::string best;
        std::vector<int> bestV;
        for (auto& x : g_mcVers) {
            if (x.type != "release") continue;
            std::vector<int> xv = parseVer(x.id);
            if (xv.empty()) continue;
            if (cmp(xv, tb) > 0) continue;   // 比 base 新，跳过
            if (best.empty() || cmp(xv, bestV) > 0) { best = x.id; bestV = xv; }
        }
        if (!best.empty()) return best;
    }
    return base;
}

std::string CurrentMcVersion() {
    if (g_selVersion < 0 || g_selVersion >= (int)g_versions.size()) return "";
    std::string id = g_versions[g_selVersion];

    // 1) 版本 JSON 里的 inheritsFrom 最准
    {
        fs::path jp = GameDirPath() / L"versions" / fs::u8path(id) / fs::u8path(id + ".json");
        std::ifstream f{ jp };
        if (f) {
            std::stringstream ss; ss << f.rdbuf();
            std::string s = ss.str();
            std::regex re("\"inheritsFrom\"\\s*:\\s*\"([^\"]+)\"");
            std::smatch m;
            if (std::regex_search(s, m, re)) return m[1].str();
        }
    }

    // 2) 用官方版本清单做最长前缀匹配（"26.3-Fabric" -> "26.3"）
    {
        std::lock_guard<std::mutex> lk(g_mcVersMutex);
        if (!g_mcVers.empty()) {
            std::string best;
            for (auto& v : g_mcVers) {
                const std::string& cand = v.id;
                if (cand.size() > id.size()) continue;
                if (id.compare(0, cand.size(), cand) != 0) continue;
                if (cand.size() > best.size()) best = cand;
            }
            if (!best.empty()) return best;
        }
    }

    // 3) 兜底：砍掉 -fabric / -forge / -neoforge / -quilt 及其后内容
    std::string low = id;
    for (auto& c : low) c = (char)tolower((unsigned char)c);
    const char* seps[] = { "-fabric", "-forge", "-neoforge", "-quilt", " fabric", " forge" };
    for (auto* s : seps) {
        size_t pos = low.find(s);
        if (pos != std::string::npos && pos > 0) return id.substr(0, pos);
    }
    return id;
}

// ---------------- InstanceModsDir ----------------
fs::path InstanceModsDir() {
    fs::path mcDir = GameDirPath();
    if (g_selVersion >= 0 && g_selVersion < (int)g_versions.size() &&
        ShouldIsolate(g_versions[g_selVersion], mcDir))
        return mcDir / L"versions" / fs::u8path(g_versions[g_selVersion]) / L"mods";
    return mcDir / L"mods";
}

// ---------------- RefreshInstalledMods ----------------
void RefreshInstalledMods() {
    g_modFiles.clear();
    std::error_code ec;
    fs::path d = InstanceModsDir();
    if (fs::exists(d, ec)) {
        for (auto& e : fs::directory_iterator(d, ec)) {
            if (!e.is_regular_file()) continue;
            std::string n = WToU8(e.path().filename().wstring());
            if (n.size() > 4 && (n.substr(n.size() - 4) == ".jar" ||
                                 n.substr(n.size() - 13) == ".jar.disabled"))
                g_modFiles.push_back(n);
        }
        std::sort(g_modFiles.begin(), g_modFiles.end());
    }
}

// ---------------- 按指定实例枚举模组 ----------------
fs::path ModsDirOf(const std::string& versionId) {
    fs::path mcDir = GameDirPath();
    if (ShouldIsolate(versionId, mcDir))
        return mcDir / L"versions" / fs::u8path(versionId) / L"mods";
    return mcDir / L"mods";
}

std::vector<std::string> ListModsOf(const std::string& versionId) {
    std::vector<std::string> out;
    std::error_code ec;
    fs::path d = ModsDirOf(versionId);
    if (!fs::exists(d, ec)) return out;
    for (auto& e : fs::directory_iterator(d, ec)) {
        if (!e.is_regular_file()) continue;
        std::string n = WToU8(e.path().filename().wstring());
        if (n.size() > 4 && (n.substr(n.size() - 4) == ".jar" ||
                             (n.size() > 13 && n.substr(n.size() - 13) == ".jar.disabled")))
            out.push_back(n);
    }
    std::sort(out.begin(), out.end());
    return out;
}

void ToggleModIn(const std::string& versionId, const std::string& fileName, std::string& err) {
    fs::path dir = ModsDirOf(versionId);
    std::error_code ec;
    bool disabled = (fileName.size() > 13 && fileName.substr(fileName.size() - 13) == ".jar.disabled");
    std::string target = disabled ? fileName.substr(0, fileName.size() - 9) : (fileName + ".disabled");
    fs::rename(dir / fs::u8path(fileName), dir / fs::u8path(target), ec);
    if (ec) { err = "重命名失败：" + ec.message(); return; }
    err.clear();
}

bool DeleteModIn(const std::string& versionId, const std::string& fileName, std::string& err) {
    fs::path dir = ModsDirOf(versionId);
    std::error_code ec;
    fs::remove(dir / fs::u8path(fileName), ec);
    if (ec) { err = "删除失败：" + ec.message(); return false; }
    err.clear();
    return true;
}

// ---------------- UrlEncode ----------------
static std::string UrlEncode(const std::string& s) {
    static const char* hex = "0123456789ABCDEF";
    std::string out; out.reserve(s.size() * 3);
    for (unsigned char c : s) {
        if ((c >= 'A' && c <= 'Z') || (c >= 'a' && c <= 'z') || (c >= '0' && c <= '9') ||
            c == '-' || c == '_' || c == '.' || c == '~') out.push_back((char)c);
        else { out.push_back('%'); out.push_back(hex[c >> 4]); out.push_back(hex[c & 0x0F]); }
    }
    return out;
}

// ============================================================================
//  账号头像（MC 皮肤头部渲染）
//
//  数据来源优先级：
//    ① 本地已保存的皮肤 PNG（账号的 a.skin 或 %APPDATA%\ReignLaunch\skins\<name>.png）
//    ② 在线拉取：Crafatar（按 UUID）→ 玩家名查询 UUID 再拉
//    ③ 全部失败 → 内置 Steve 皮肤
//
//  头像 = 皮肤图里 (8,8)-(16,16) 的 8x8 脸部 + 头顶层（40,8）叠加
// ============================================================================

#include <FL/Fl_RGB_Image.H>

struct AvatarTex {
    std::shared_ptr<Fl_RGB_Image> img;   // 用 shared_ptr 防止 UI 线程持有悬空指针
    bool loaded = false;
    bool fallback = false;   // true = Steve 兜底（有更好的头像时可替换）
};

static std::mutex                        g_avatarMutex;
static std::map<std::string, AvatarTex>  g_avatarCache;   // key = 账号名
static std::atomic<int>                  g_avatarGen{ 0 };
static std::atomic<unsigned int>          g_avatarStamp{ 0 };   // 头像变化版本号
static std::atomic<bool>                 g_avatarFetching{ false };   // 防止线程堆积

// ============================================================================
//  最小 PNG 解码器（只处理皮肤用得到的格式）
//    - 8 位色深，颜色类型 6(RGBA) / 2(RGB) / 3(调色板)
//    - 不使用交错
//  输出：RGB 缓冲区（丢弃 alpha，皮肤头部不需要透明）
// ============================================================================

static unsigned ReadU32BE(const unsigned char* p) {
    return ((unsigned)p[0] << 24) | ((unsigned)p[1] << 16) | ((unsigned)p[2] << 8) | p[3];
}

static int PaethPredictor(int a, int b, int c) {
    int p = a + b - c;
    int pa = p > a ? p - a : a - p;
    int pb = p > b ? p - b : b - p;
    int pc = p > c ? p - c : c - p;
    if (pa <= pb && pa <= pc) return a;
    if (pb <= pc) return b;
    return c;
}

// 解码 PNG；成功返回 true，out 为 RGB 数据（w*h*3）
static bool DecodePngRGB(const std::vector<unsigned char>& png,
                         int& outW, int& outH,
                         std::vector<unsigned char>& out) {
    static const unsigned char kSig[8] = { 0x89, 'P', 'N', 'G', 0x0D, 0x0A, 0x1A, 0x0A };
    if (png.size() < 60) return false;
    if (memcmp(png.data(), kSig, 8) != 0) return false;

    size_t pos = 8;
    int w = 0, h = 0, bitDepth = 0, colorType = 0, interlace = 0;
    std::vector<unsigned char> idat;
    std::vector<unsigned char> palette;   // RGB 三联

    while (pos + 8 <= png.size()) {
        unsigned len  = ReadU32BE(&png[pos]);
        std::string type((const char*)&png[pos + 4], 4);
        pos += 8;
        if (pos + len > png.size()) break;

        const unsigned char* d = &png[pos];

        if (type == "IHDR" && len >= 13) {
            w         = (int)ReadU32BE(d);
            h         = (int)ReadU32BE(d + 4);
            bitDepth  = d[8];
            colorType = d[9];
            interlace = d[12];
        } else if (type == "PLTE") {
            palette.assign(d, d + len);
        } else if (type == "IDAT") {
            idat.insert(idat.end(), d, d + len);
        } else if (type == "IEND") {
            break;
        }
        pos += len + 4;   // 跳过 CRC
    }
    // 皮肤最大 64x64，1024 已极宽容（1024x1024 RGBA = 4MB）
    if (w <= 0 || h <= 0 || w > 1024 || h > 1024) return false;
    if ((long long)w * h > 1024LL * 1024LL) return false;
    if ((long long)w * h > 4096LL * 4096LL) return false;
    if (bitDepth != 8 || interlace != 0) return false;
    if (idat.empty()) return false;

    int channels = 0;
    switch (colorType) {
        case 6: channels = 4; break;   // RGBA
        case 2: channels = 3; break;   // RGB
        case 3: channels = 1; break;   // 调色板
        default: return false;
    }

    // 解压
    // ★ PNG 的 IDAT 是 zlib 流（2 字节 zlib 头 + deflate + adler32），
    //   必须带 TINFL_FLAG_PARSE_ZLIB_HEADER 才会剥掉 zlib 头。
    //   原来 flags 传 0，miniz 会把 zlib 头当成 deflate 数据去解，
    //   直接解压失败返回 NULL —— 这才是「所有账号头像都不显示、
    //   全退回内置 Steve」的真正原因（换皮肤当然也没用）。
    size_t rawLen = (size_t)h * (1 + (size_t)w * channels);
    size_t expected = rawLen;
    unsigned char* raw = (unsigned char*)tinfl_decompress_mem_to_heap(
        idat.data(), idat.size(), &rawLen, TINFL_FLAG_PARSE_ZLIB_HEADER);
    if (!raw) return false;
    // 解压长度必须正好等于期望的扫描行总和，否则数据不完整
    if (rawLen!= expected) { mz_free(raw); return false; }

    // 反滤波
    std::vector<unsigned char> img((size_t)w * h * channels);
    size_t stride = (size_t)w * channels;
    for (int y = 0; y < h; ++y) {
        unsigned char ft = raw[(size_t)y * (stride + 1)];
        const unsigned char* src = raw + (size_t)y * (stride + 1) + 1;
        unsigned char* dst = img.data() + (size_t)y * stride;
        const unsigned char* prev = (y > 0) ? (img.data() + (size_t)(y - 1) * stride) : nullptr;

        // ★ 滤波类型只可能是 0..4，别拿 rawLen 当错误标志（它已被解压结果占用）
        if (ft > 4) { mz_free(raw); return false; }

        for (size_t x = 0; x < stride; ++x) {
            int a = (x >= (size_t)channels) ? dst[x - channels] : 0;
            int b = prev ? prev[x] : 0;
            int c = (prev && x >= (size_t)channels) ? prev[x - channels] : 0;
            int v = src[x];
            switch (ft) {
                case 0: break;
                case 1: v += a; break;
                case 2: v += b; break;
                case 3: v += (a + b) / 2; break;
                case 4: v += PaethPredictor(a, b, c); break;
            }
            dst[x] = (unsigned char)(v & 0xFF);
        }
    }
    mz_free(raw);

    // 转 RGB
    out.assign((size_t)w * h * 3, 0);
    for (size_t i = 0; i < (size_t)w * h; ++i) {
        if (colorType == 3) {
            int idx = img[i];
            size_t pi = (size_t)idx * 3;
            if (pi + 2 < palette.size()) {
                out[i * 3 + 0] = palette[pi];
                out[i * 3 + 1] = palette[pi + 1];
                out[i * 3 + 2] = palette[pi + 2];
            }
        } else {
            out[i * 3 + 0] = img[i * channels + 0];
            out[i * 3 + 1] = img[i * channels + 1];
            out[i * 3 + 2] = img[i * channels + 2];
        }
    }

    outW = w;
    outH = h;
    return true;
}

// 内置 Steve 头像（真实材质 8x8 脸部，从官方皮肤提取）
static const unsigned char kSteveHead8x8[8][8][3] = {
    // R  G  B
    {{ 45, 32, 12},{ 55, 38, 17},{ 65, 41, 19},{ 67, 38, 16},{ 69, 41, 18},{ 65, 41, 19},{ 53, 36, 14},{ 39, 27,  6}},
    {{ 49, 27,  9},{ 62, 38, 19},{ 59, 29,  5},{ 76, 41, 17},{ 74, 39, 14},{ 60, 30,  6},{ 68, 44, 25},{ 57, 35, 17}},
    {{ 67, 28, 14},{140, 99, 81},{170,126,100},{178,133,103},{166,120, 90},{163,119, 93},{140, 99, 81},{ 73, 34, 20}},
    {{148,102, 88},{159,114, 98},{168,122, 98},{167,121, 95},{163,117, 92},{167,120, 97},{163,118,101},{153,108, 94}},
    {{165,122,104},{255,237,222},{105, 63, 52},{155,113,104},{147,105, 96},{107, 66, 55},{255,245,230},{162,120,102}},
    {{151,107, 85},{165,122,104},{157,117,108},{ 98, 60, 55},{100, 63, 57},{163,123,114},{158,115, 98},{150,106, 84}},
    {{137, 88, 66},{138, 91, 70},{ 76, 35, 19},{103, 66, 53},{109, 72, 59},{ 72, 32, 16},{141, 94, 74},{132, 83, 61}},
    {{144, 93, 70},{122, 76, 53},{ 71, 31, 13},{ 73, 37, 19},{ 63, 27, 10},{ 76, 35, 17},{127, 81, 58},{143, 92, 68}},
};

static Fl_RGB_Image* MakeSteveHead(int size) {
    // 先画 8x8，再每像素放大到 size/8
    int scale = size / 8;
    if (scale < 1) scale = 1;
    int side = 8 * scale;
    unsigned char* buf = new unsigned char[side * side * 3];
    for (int y = 0; y < 8; ++y)
        for (int x = 0; x < 8; ++x)
            for (int dy = 0; dy < scale; ++dy)
                for (int dx = 0; dx < scale; ++dx) {
                    int px = x * scale + dx, py = y * scale + dy;
                    unsigned char* p = buf + (py * side + px) * 3;
                    p[0] = kSteveHead8x8[y][x][0];
                    p[1] = kSteveHead8x8[y][x][1];
                    p[2] = kSteveHead8x8[y][x][2];
                }
    // ★ ld=0：像素缓冲交给 FLTK 释放，否则每刷新一次就泄漏一份
    return new Fl_RGB_Image(buf, side, side, 3, side * 3);
}

// 从皮肤 PNG 里截出头部（8x8 脸部 + 可选的头顶层）并放大
// ★ 拆成两步：先解码，再裁头。这样在线拿到的 PNG 可以直接从内存生成头像，
//   不必先落盘再读回（原来必须写文件才走得通，在线皮肤经常因此拿不到）。
static Fl_RGB_Image* HeadFromDecoded(const std::vector<unsigned char>& rgb,
                                     int sw, int sh, int size) {
    if (sw < 64 || sh < 32) return nullptr;   // 皮肤至少 64x32
    if (rgb.size() < (size_t)sw * sh * 3) return nullptr;

    int scale = size / 8;
    if (scale < 1) scale = 1;
    int side = 8 * scale;
    unsigned char* out = new unsigned char[side * side * 3];

    auto px = [&](int x, int y, int& r, int& g, int& b) -> bool {
        if (x < 0 || y < 0 || x >= sw || y >= sh) { r = g = b = 0; return false; }
        const unsigned char* p = rgb.data() + ((size_t)y * sw + x) * 3;
        r = p[0]; g = p[1]; b = p[2];
        return true;
    };

    // 脸部 (8,8)-(16,16)，再叠加帽子/头饰层 (40,8)-(48,16)（64x64 皮肤）
    for (int y = 0; y < 8; ++y)
        for (int x = 0; x < 8; ++x) {
            int r = 0, g = 0, b = 0;
            px(8 + x, 8 + y, r, g, b);
            if (sh >= 64 && sw >= 64) {
                int hr = 0, hg = 0, hb = 0;
                if (px(40 + x, 8 + y, hr, hg, hb) && (hr || hg || hb)) { r = hr; g = hg; b = hb; }
            }
            for (int dy = 0; dy < scale; ++dy)
                for (int dx = 0; dx < scale; ++dx) {
                    int ox = x * scale + dx, oy = y * scale + dy;
                    unsigned char* p = out + ((size_t)oy * side + ox) * 3;
                    p[0] = (unsigned char)r;
                    p[1] = (unsigned char)g;
                    p[2] = (unsigned char)b;
                }
        }

    return new Fl_RGB_Image(out, side, side, 3, side * 3);
}

// 从 PNG 内存字节直接生成头部（在线皮肤用）
static Fl_RGB_Image* HeadFromSkinBytes(const std::vector<unsigned char>& png, int size = 32) {
    int sw = 0, sh = 0;
    std::vector<unsigned char> rgb;
    if (!DecodePngRGB(png, sw, sh, rgb)) return nullptr;
    return HeadFromDecoded(rgb, sw, sh, size);
}

static Fl_RGB_Image* HeadFromSkin(const std::string& pngPath, int size) {
    std::ifstream f(fs::u8path(pngPath), std::ios::binary);
    if (!f) return nullptr;
    std::vector<unsigned char> png((std::istreambuf_iterator<char>(f)), std::istreambuf_iterator<char>());
    f.close();
    if (png.empty()) return nullptr;
    return HeadFromSkinBytes(png, size);
}

// 标准 Base64 解码（Yggdrasil 的 textures 属性是这个格式）
static std::string Base64Decode(const std::string& in) {
    static int tbl[256];
    static bool init = false;
    if (!init) {
        for (int i = 0; i < 256; ++i) tbl[i] = -1;
        const char* a = "ABCDEFGHIJKLMNOPQRSTUVWXYZabcdefghijklmnopqrstuvwxyz0123456789+/";
        for (int i = 0; i < 64; ++i) tbl[(unsigned char)a[i]] = i;
        init = true;
    }
    std::string out;
    out.reserve(in.size() * 3 / 4 + 4);
    int buf = 0, bits = 0;
    for (unsigned char c : in) {
        int v = tbl[c];
        if (v < 0) continue;          // 跳过换行/等号等
        buf = (buf << 6) | v;
        bits += 6;
        if (bits >= 8) {
            bits -= 8;
            out.push_back((char)((buf >> bits) & 0xFF));
        }
    }
    return out;
}

static fs::path SkinsDir() {
    if (g_dataDir.empty()) return fs::path();
    return fs::u8path(g_dataDir) / L"skins";
}


// 拉取并生成头像（成功则写入 g_avatarCache）
// ★ 头像来源优先级按账号类型区分 —— 这是之前全部出错的根源：
//
//   离线账号（type=offline）
//     ① 本地皮肤（用户换的 skins/<name>.png，或实例皮肤）
//     ② Steve
//     ✗ 绝不联网：离线 UUID 是本地算出来的，Mojang 里根本没有，
//       Crafatar 对这类 UUID 有时会返回别人的皮/随机皮，
//       这正是「默认皮肤不是 Steve」的原因。
//
//   第三方账号（type=thirdparty，如 littleskin）
//     ① 用户手动换过的皮肤（本地优先，不然点了换皮肤会被在线覆盖）
//     ② 认证服务器 profile 接口 → textures.SKIN.url
//     ③ Steve
//
//   微软账号（type=microsoft）
//     ① 用户手动换过的皮肤
//     ② Crafatar / mc-heads（用正版 UUID）
//     ③ Steve
static void BuildAvatarFor(const std::string& name, const std::string& uuid,
                           const std::string& skinLocal, const std::string& server,
                           const std::string& accType, int gen) {
    if (g_appClosing.load()) return;

    Fl_RGB_Image* head = nullptr;

    // ---------- ① 在线：第三方皮肤站（Yggdrasil textures）----------
    // littleskin 等皮肤站的纹理不在 Mojang 数据库里，必须走它自己的 API：
    //   <server>/textures/<uuid>  →  { "SKIN": { "url": "..." } }
    std::string cleanUuid;
    for (char ch : uuid) if (ch != '-' && ch != ' ') cleanUuid += ch;


    // ★ 每个账号一个独立目录：avatars/<accountKey>/skin.png
    //   accountKey 优先用 uuid（改名也不会串），没有就退化成名字。
    //   这样再也不会有「两个账号共用一张皮」或「名字一变头像就丢」的问题。
    std::string accKey = cleanUuid;
    if (accKey.empty()) {
        for (char ch : name) {
            if (ch == '\\' || ch == '/' || ch == ':' || ch == '*' || ch == '?' ||
                ch == '"' || ch == '<' || ch == '>' || ch == '|') ch = '_';
            accKey.push_back(ch);
        }
    }
    auto avatarDir = [&]() -> fs::path {
        if (g_dataDir.empty()) return fs::path();
        return fs::u8path(g_dataDir) / L"avatars" / fs::u8path(accKey);
    };
    auto avatarPng = [&]() -> fs::path {
        fs::path d = avatarDir();
        if (d.empty()) return fs::path();
        return d / L"skin.png";
    };

    // 保存这张账号皮肤到自己的目录
    auto saveAvatar = [&](const std::vector<unsigned char>& data) -> bool {
        if (g_dataDir.empty() || accKey.empty()) return false;
        fs::path d = avatarDir();
        std::error_code ec;
        fs::create_directories(d, ec);
        fs::path f = d / L"skin.png";
        std::ofstream o(f, std::ios::binary | std::ios::trunc);
        if (!o) return false;
        o.write((const char*)data.data(), (std::streamsize)data.size());
        return true;
    };

    // 直接从这张皮肤 PNG 数据生成头像（不落盘）
    auto headFromData = [&](const std::vector<unsigned char>& data) -> Fl_RGB_Image* {
        if (data.size() < 100) return nullptr;
        if (!(data[0] == 0x89 && data[1] == 'P' && data[2] == 'N' && data[3] == 'G')) return nullptr;
        int w = 0, h = 0;
        std::vector<unsigned char> rgb;
        if (!DecodePngRGB(data, w, h, rgb)) return nullptr;
        if (w < 64 || h < 32) return nullptr;
        return HeadFromDecoded(rgb, w, h, 32);
    };

    // 下载皮肤 → 存到账号目录 → 生成头像
    auto fetchAndSave = [&](const std::string& u) -> Fl_RGB_Image* {
        if (u.empty() || g_appClosing.load()) return nullptr;
        std::vector<unsigned char> data;
        std::string err;
        if (!HttpRequest(u, "GET", "", "", data, err)) return nullptr;
        Fl_RGB_Image* img = headFromData(data);
        if (!img) return nullptr;
        saveAvatar(data);
        return img;
    };

    // 读本账号自己的缓存
    auto tryAvatarCache = [&]() -> Fl_RGB_Image* {
        fs::path p = avatarPng();
        if (p.empty() || !FileExists(p)) return nullptr;
        return HeadFromSkin(WToU8(p.wstring()), 32);
    };

    auto tryUrl = [&](const std::string& u) -> Fl_RGB_Image* {
        return fetchAndSave(u);
    };

    // ---- 用户「手动换过」的皮肤 ----
    // 只认 skins/<账号名>.png。skinLocal（a.skin）是老版本可能用邮箱命名的旧路径，
    // 直接信它会把不相关的图当成当前账号的头像，所以这里只作最后兜底。
    auto tryLocalManual = [&]() -> Fl_RGB_Image* {
        if (!g_dataDir.empty() && !name.empty()) {
            fs::path p = SkinsDir() / fs::u8path(name + ".png");
            if (FileExists(p)) {
                Fl_RGB_Image* img = HeadFromSkin(WToU8(p.wstring()), 32);
                if (img) return img;
            }
        }
        // ★ 旧版 skinLocal（可能是邮箱命名的历史路径，内容可能失效）不再作为头像来源，
        //   否则换了皮肤仍然显示旧图。账号的真实皮肤统一存 avatars/<uuid>/skin.png。
        return nullptr;
    };

    auto tryLocal = [&]() -> Fl_RGB_Image* {
        if (Fl_RGB_Image* img = tryLocalManual()) return img;
        return tryAvatarCache();
    };

    // 第三方皮肤站：<server>/sessionserver/session/minecraft/profile/<uuid32>
    // 返回 properties[].value 是 base64(JSON)，里面 textures.SKIN.url 才是 PNG。
    auto fetchYggdrasilSkin = [&]() -> Fl_RGB_Image* {
        std::string base = TrimSlash(server);
        std::string profUrl = base + "/sessionserver/session/minecraft/profile/" + cleanUuid;
        std::string err;
        std::string body = HttpGetString(profUrl, err);
        if (body.empty()) return nullptr;
        json pj = json::parse(body, nullptr, false);
        if (!pj.is_object() || !pj.contains("properties") || !pj["properties"].is_array())
            return nullptr;
        for (auto& prop : pj["properties"]) {
            if (!prop.is_object()) continue;
            if (prop.value("name", std::string()) != "textures") continue;
            std::string b64 = prop.value("value", std::string());
            if (b64.empty()) continue;
            json tj = json::parse(Base64Decode(b64), nullptr, false);
            if (!tj.is_object() || !tj.contains("textures") || !tj["textures"].is_object())
                return nullptr;
            if (!tj["textures"].contains("SKIN") || !tj["textures"]["SKIN"].is_object())
                return nullptr;
            std::string skinUrl = tj["textures"]["SKIN"].value("url", std::string());
            return tryUrl(skinUrl);   // tryUrl 内部会存进本账号目录
        }
        return nullptr;
    };

    const bool isOffline = (accType == "offline");

    // ============ 来源决策 ============
    // ★ 关键改动：联网账号（第三方 / 微软）每次启动都重新拉取，
    //   磁盘缓存只在「拉取失败」时兜底；离线账号永远只读本地。
    //
    // 之前的问题：一旦缓存过一张坏图，就再也换不掉，头像永远是错的。
    if (isOffline) {
        // 离线账号：本地手动皮肤 → 本账号缓存 → Steve，绝不联网
        if (!head) head = tryLocalManual();
        if (!head) head = tryAvatarCache();
    } else {
        // ① 用户手动换过皮肤（skins/<账号名>.png）→ 尊重用户选择
        head = tryLocalManual();

        // ② 没手动设过：每次都联网拉最新，拉不到才用本账号缓存
        if (!head) {
            if (!server.empty() && cleanUuid.size() >= 32)
                head = fetchYggdrasilSkin();          // 第三方皮肤站
            if (!head && cleanUuid.size() >= 32) {
                head = tryUrl("https://crafatar.com/skins/" + cleanUuid);
                if (!head) head = tryUrl("https://mc-heads.net/skin/" + cleanUuid);
            }
        }
        // ③ 联网失败 → 用本账号上次成功的缓存
        if (!head) head = tryAvatarCache();
    }

    // ④ 兜底：Steve（标记为 fallback，不覆盖已有的真实头像）
    bool isFallback = false;
    if (!head) { head = MakeSteveHead(32); isFallback = true; }

    if (gen != g_avatarGen.load()) { delete head; return; }

    std::lock_guard<std::mutex> lk(g_avatarMutex);
    // ★ 已经缓存了真实头像时，不要用 Steve 兜底覆盖（否则头像会来回变）
    if (isFallback) {
        auto ex = g_avatarCache.find(name);
        if (ex != g_avatarCache.end() && ex->second.img && !ex->second.fallback) {
            delete head;
            return;
        }
    }
    auto it = g_avatarCache.find(name);
    // shared_ptr 自动释放旧图
    AvatarTex t;
    t.img.reset(head);
    t.loaded = true;
    t.fallback = isFallback;
    g_avatarCache[name] = t;
    ++g_avatarStamp;   // 通知 UI 刷新
}

// UI 线程：取头像（没有就返回 nullptr，由后台线程补充）
static std::shared_ptr<Fl_RGB_Image> GetAvatar(const std::string& name) {
    std::lock_guard<std::mutex> lk(g_avatarMutex);
    auto it = g_avatarCache.find(name);
    if (it != g_avatarCache.end() && it->second.img) return it->second.img;
    return nullptr;
}

// 清除某个账号的头像缓存（换皮肤后必须调用）
static void ClearAvatar(const std::string& name) {
    std::lock_guard<std::mutex> lk(g_avatarMutex);
    g_avatarCache.erase(name);
    ++g_avatarStamp;
}

// ============================================================
//  换皮肤：同步生成新头像，绕开 gen 机制
// ============================================================
// ★ 原实现有两个坑，导致「换了皮肤头像还是旧的」：
//  1) 先 ++g_avatarGen() 再起线程，而 BuildAvatarFor 结束时会检查
//     gen != g_avatarGen 就丢弃结果 —— 只要有别的刷新同时在跑，
//     刚生成的正确头像就被自己丢掉了。
//  2) 头像线程若走在线拉取，会把这个账号「刚换上的本地皮肤」用
//     Crafatar 的服务器皮肤覆盖写回 skins/<name>.png。
//  这里改成：只读本地皮肤、直接同步写缓存、不经过 gen 校验。
static void RebuildAvatarFromLocal(const std::string& name, const std::string& skinPath) {
    std::vector<fs::path> cands;
    if (!skinPath.empty()) cands.push_back(fs::u8path(skinPath));
    if (!g_dataDir.empty()) cands.push_back(SkinsDir() / fs::u8path(name + ".png"));

    Fl_RGB_Image* head = nullptr;
    for (auto& p : cands) {
        if (!FileExists(p)) continue;
        head = HeadFromSkin(WToU8(p.wstring()), 32);
        if (head) break;
    }
    if (!head) head = MakeSteveHead(32);

    std::lock_guard<std::mutex> lk(g_avatarMutex);
    AvatarTex t;
    t.img.reset(head);
    t.loaded = true;
    // 换新图前先把旧图从缓存摘掉，确保 UI 拿到的是新指针
    g_avatarCache.erase(name);
    g_avatarCache[name] = t;
    ++g_avatarStamp;
}

// 同步版本：解码会花几毫秒，放后台线程更稳。
// 注意：这里不能直接引用 P_COUNT / g_pages / g_win ——
// 它们是第九部分（界面层）才定义的，本函数在第七部分。
// 重绘统一交给 ui_tick 的 g_avatarStamp 巡检处理。
static void RebuildAvatarFromLocalAsync(const std::string& name, const std::string& skinPath) {
    std::thread([name, skinPath]() {
        try { std::locale::classic(); } catch (...) {}
        RebuildAvatarFromLocal(name, skinPath);
        Fl::awake();   // 唤醒 UI 线程，让它跑一轮 ui_tick 读到新 stamp
    }).detach();
}

static bool HasAvatar(const std::string& name) {
    std::lock_guard<std::mutex> lk(g_avatarMutex);
    auto it = g_avatarCache.find(name);
    return it != g_avatarCache.end() && it->second.img != nullptr;
}

// 为所有账号补充头像（后台线程调用）
// ★ 以前一直卡在「本地没有皮肤就 Steve」，现在会先按账号类型在线拉取：
//   第三方 → 皮肤站 textures API，微软 → Crafatar/mc-heads。
//   force=true 时联网账号强制重拉（启动时用），离线账号始终只读本地。
static void RefreshAllAvatars(bool force = false) {
    int gen = ++g_avatarGen;
    std::vector<std::thread> ths;
    for (auto& a : g_cfg.accounts) {
        if (g_appClosing.load()) break;
        // ★ 强制模式（启动时）：联网账号即使已有头像也重新拉一遍，
        //   这样在皮肤站换了皮，下次启动就能看到；离线账号只读本地，跳过。
        if (!force) {
            if (HasAvatar(a.name)) continue;
        } else if (a.type == "offline") {
            if (HasAvatar(a.name)) continue;
        }
        std::string nm = a.name, uid = a.uuid, sk = a.skin, srv = a.server, ty = a.type;
        ths.emplace_back([nm, uid, sk, srv, ty, gen]() {
            try { std::locale::classic(); } catch (...) {}
            BuildAvatarFor(nm, uid, sk, srv, ty, gen);
        });
    }
    for (auto& t : ths) if (t.joinable()) t.join();
}

// ============================================================================
//  通用图片解码（PNG / JPEG / WebP，走 WIC，返回 4 通道 RGBA）
// ============================================================================
#include <wincodec.h>

static bool DecodeImageByWIC(const std::wstring& path, int& w, int& h,
                             std::vector<unsigned char>& rgba) {
    // ★ COM 必须每个线程单独初始化（WIC 是多线程模型 COM 对象），
    //   不能用 static once_flag —— 否则只有第一个线程能用，其它线程解码全失败。
    static thread_local bool comInit = false;
    if (!comInit) {
        HRESULT hr = CoInitializeEx(nullptr, COINIT_MULTITHREADED);
        // RPC_E_CHANGED_MODE 说明本线程已用别的模式初始化过，也能用
        if (SUCCEEDED(hr) || hr == RPC_E_CHANGED_MODE) comInit = true;
    }

    static IWICImagingFactory* factory = nullptr;
    static std::once_flag once;
    std::call_once(once, []() {
        CoCreateInstance(CLSID_WICImagingFactory, nullptr, CLSCTX_INPROC_SERVER,
                         IID_PPV_ARGS(&factory));
    });
    if (!factory) return false;

    IWICBitmapDecoder* dec = nullptr;
    if (FAILED(factory->CreateDecoderFromFilename(path.c_str(), nullptr,
            GENERIC_READ, WICDecodeMetadataCacheOnLoad, &dec)) || !dec) return false;

    IWICBitmapFrameDecode* frame = nullptr;
    bool ok = false;
    if (SUCCEEDED(dec->GetFrame(0, &frame)) && frame) {
        UINT uw = 0, uh = 0;
        if (SUCCEEDED(frame->GetSize(&uw, &uh)) && uw > 0 && uh > 0 && uw <= 512 && uh <= 512) {
            IWICFormatConverter* conv = nullptr;
            if (SUCCEEDED(factory->CreateFormatConverter(&conv)) && conv) {
                if (SUCCEEDED(conv->Initialize(frame, GUID_WICPixelFormat32bppRGBA,
                        WICBitmapDitherTypeNone, nullptr, 0.0, WICBitmapPaletteTypeCustom))) {
                    rgba.assign((size_t)uw * uh * 4, 0);
                    if (SUCCEEDED(conv->CopyPixels(nullptr, uw * 4, (UINT)rgba.size(), rgba.data()))) {
                        w = (int)uw; h = (int)uh;
                        ok = true;
                    }
                }
                conv->Release();
            }
        }
    }
    if (frame) frame->Release();
    if (dec) dec->Release();
    return ok;
}

// ============================================================================
//  模组图标缓存（按 slug 存 32x32 小图）
// ============================================================================
static std::mutex                                              g_modIconMtx;
static std::map<std::string, std::shared_ptr<Fl_RGB_Image>>    g_modIcons;
static std::set<std::string>                                   g_modIconPending;
static std::atomic<unsigned int>                               g_modIconStamp{ 0 };

static void FetchModIcon(const std::string& slug, const std::string& url);

// ★ 请求拉取图标：只入队一次，由单个后台线程串行处理（绝不在 draw() 里开线程）
static std::mutex                                     g_modIconJobMtx;
static std::vector<std::pair<std::string,std::string>> g_modIconJobs;
static std::atomic<bool>                              g_modIconWorker{ false };

static void ModIconWorkerLoop() {
    for (;;) {
        std::pair<std::string,std::string> job;
        {
            std::lock_guard<std::mutex> lk(g_modIconJobMtx);
            if (g_modIconJobs.empty()) { g_modIconWorker = false; return; }
            job = g_modIconJobs.front();
            g_modIconJobs.erase(g_modIconJobs.begin());
        }
        try { std::locale::classic(); } catch (...) {}
        FetchModIcon(job.first, job.second);
    }
}

static void RequestModIcon(const std::string& slug, const std::string& url) {
    if (slug.empty() || url.empty()) return;
    {
        std::lock_guard<std::mutex> lk(g_modIconMtx);
        if (g_modIcons.count(slug) || g_modIconPending.count(slug)) return;
        g_modIconPending.insert(slug);   // 先占位，防止重复入队
    }
    { std::lock_guard<std::mutex> lk(g_modIconJobMtx); g_modIconJobs.push_back({ slug, url }); }
    if (!g_modIconWorker.exchange(true)) {
        std::thread([]() {
            ModIconWorkerLoop();
        }).detach();
    }
}

static std::shared_ptr<Fl_RGB_Image> GetModIcon(const std::string& slug) {
    std::lock_guard<std::mutex> lk(g_modIconMtx);
    auto it = g_modIcons.find(slug);
    return (it != g_modIcons.end()) ? it->second : nullptr;
}

// 后台拉一个模组图标并缓存；缩放到 32x32
static void FetchModIcon(const std::string& slug, const std::string& url) {
    if (slug.empty() || url.empty() || g_appClosing.load()) return;
    // ★ 注意：此前 RequestModIcon 已把 slug 放进 g_modIconPending 占位，
    //   这里只检查「是否已解码完成」，不能因为 pending 就返回。
    {
        std::lock_guard<std::mutex> lk(g_modIconMtx);
        if (g_modIcons.count(slug)) return;   // 已解码，无需重复
    }

    // 下载到临时文件
    fs::path tmp = fs::path(g_dataDir) / L"mod_icons";
    std::error_code ec;
    fs::create_directories(tmp, ec);
    std::string ext = ".img";
    if (url.size() > 5) {
        std::string lw = url.substr(url.size() - 5);
        for (char& ch : lw) ch = (char)std::tolower((unsigned char)ch);
        if (lw.find(".webp") != std::string::npos) ext = ".webp";
        else if (lw.find(".png") != std::string::npos) ext = ".png";
        else if (lw.find(".jpg") != std::string::npos) ext = ".jpg";
    }
    std::string safeSlug;
    for (char ch : slug) safeSlug += (std::isalnum((unsigned char)ch) ? ch : '_');
    fs::path dst = tmp / fs::u8path(safeSlug + ext);

    if (!FileExists(dst)) {
        std::vector<unsigned char> data;
        std::string e;
        if (!HttpRequest(url, "GET", "", "", data, e)) {
            std::lock_guard<std::mutex> lk(g_modIconMtx);
            g_modIconPending.erase(slug);
            return;
        }
        std::ofstream f(dst, std::ios::binary | std::ios::trunc);
        if (f) f.write((const char*)data.data(), (std::streamsize)data.size());
    }

    int w = 0, h = 0;
    std::vector<unsigned char> rgba;
    std::shared_ptr<Fl_RGB_Image> img;
    bool decOk = DecodeImageByWIC(dst.wstring(), w, h, rgba);
    Log("[图标] " + slug + " 文件=" + (FileExists(dst) ? "有" : "无") +
        " 解码=" + (decOk ? "成功" : "失败") +
        " 尺寸=" + std::to_string(w) + "x" + std::to_string(h));
    if (decOk) {
        // 最近邻缩放到 32x32
        const int S = 32;
        unsigned char* buf = new unsigned char[S * S * 3];
        for (int y = 0; y < S; ++y)
            for (int x = 0; x < S; ++x) {
                int sx = x * w / S, sy = y * h / S;
                if (sx >= w) sx = w - 1;
                if (sy >= h) sy = h - 1;
                const unsigned char* p = &rgba[((size_t)sy * w + sx) * 4];
                unsigned char* o = buf + ((size_t)y * S + x) * 3;
                // 透明像素用深灰底
                int a = p[3];
                o[0] = (unsigned char)((p[0] * a + 40 * (255 - a)) / 255);
                o[1] = (unsigned char)((p[1] * a + 42 * (255 - a)) / 255);
                o[2] = (unsigned char)((p[2] * a + 46 * (255 - a)) / 255);
            }
        // ★ ld = S*3（每行字节数）；传 0 会被当成「未设置」，绘制可能异常
        img.reset(new Fl_RGB_Image(buf, S, S, 3, S * 3));   // FLTK 负责释放 buf
    }

    {
        std::lock_guard<std::mutex> lk(g_modIconMtx);
        g_modIconPending.erase(slug);
        if (img) g_modIcons[slug] = img;
        ++g_modIconStamp;
    }
}

// ---------------- FetchCurseForgeViaProxy ----------------
static bool FetchCurseForgeViaProxy(std::string query, std::string mcVersion) {
    // 依次尝试：配置的中转站 → 内置多个中转站（自动检测可用性） → 官方 API（需 Key）
    // 说明：CurseForge 官方 API 需要申请 Key；这里用公开中转站兜底
    Log("[CF] 查询 q=" + query + " mc=" + mcVersion);
    static const char* kCfMirrors[] = {
        // ★ 实测：curse.tools 已失效（20s 超时），mcim.moe / bangbang93 域名不存在
        //   官方 API（带 Key）最快 1.7s，所以优先用它
        "https://api.curse.tools/v1/cf",     // 已失效，仅作最后兜底
        "https://cf.mcim.moe/v1/cf",         // MCIM 中转站
        "https://mcim.bangbang93.com/v1/cf", // BMCLAPI 生态的中转
    };

    std::vector<std::pair<std::string, bool>> mirrors;   // (base, 是否需要 key)
    if (!g_cfg.cfProxy.empty()) mirrors.push_back({ g_cfg.cfProxy, false });
    for (const char* m : kCfMirrors) {
        bool dup = false;
        for (auto& e2 : mirrors) if (e2.first == m) { dup = true; break; }
        if (!dup) mirrors.push_back({ m, false });
    }
    // ★ 官方 API 优先（有 Key 时最快）
    if (!g_cfg.cfApiKey.empty())
        mirrors.insert(mirrors.begin(), { "https://api.curseforge.com/v1", true });

    // ★ 分级查询（与 Modrinth 一致）：版本是「推荐」不是「过滤」
    //    ① 版本 + 加载器  ② 仅加载器  ③ 都不过滤
    std::vector<std::string> qsList;
    {
        std::string q1 = "?gameId=432&classId=6&pageSize=20&sortField=2&sortOrder=desc";
        if (!query.empty()) q1 += "&searchFilter=" + UrlEncode(query);
        std::string q1v = q1;
        std::string gv = NormalizeGameVersion(mcVersion);   // ★ 快照版降级成稳定版
        if (!gv.empty()) q1v += "&gameVersion=" + UrlEncode(gv);
        qsList.push_back(q1v);   // ① 精确
        qsList.push_back(q1);    // ② 不带版本
    }
    std::string qs = qsList[0];

    // ★ 并行竞速：所有镜像同时请求，第一个成功立刻返回（避免依次超时）
    struct RaceSlot {
        std::string body;
        std::atomic<int> done{ 0 };   // 1=成功 2=失败
        std::atomic<bool> cancel{ false };
    };
    auto slots = std::make_shared<std::vector<std::shared_ptr<RaceSlot>>>();
    for (size_t i = 0; i < mirrors.size(); ++i)
        slots->push_back(std::make_shared<RaceSlot>());

    for (size_t i = 0; i < mirrors.size(); ++i) {
        auto s = (*slots)[i];
        std::string url = mirrors[i].first + "/mods/search" + qs;
        std::string ctype = "application/json";
        if (mirrors[i].second && !g_cfg.cfApiKey.empty())
            ctype += "\r\nx-api-key: " + g_cfg.cfApiKey;

        std::thread([s, url, ctype]() {
            std::vector<unsigned char> d; std::string e;
            if (s->cancel.load()) { s->done = 2; return; }
            bool ok = HttpRequest(url, "GET", "", ctype, d, e);
            if (s->cancel.load()) { s->done = 2; return; }
            if (ok && !d.empty()) { s->body = std::string(d.begin(), d.end()); s->done = 1; }
            else s->done = 2;
        }).detach();
    }

    // 等待首个成功（最多 12 秒）
    std::string best;
    for (int waited = 0; waited < 12000; waited += 30) {
        bool allDone = true;
        for (auto& s : *slots) {
            if (s->done.load() == 1 && best.empty()) { best = s->body; break; }
            if (s->done.load() == 0) allDone = false;
        }
        if (!best.empty()) break;
        if (allDone) break;
        std::this_thread::sleep_for(std::chrono::milliseconds(30));
    }
    for (auto& s : *slots) s->cancel = true;   // 取消输家
    Log("[CF] 竞速结束，best 长度=" + std::to_string(best.size()));
    if (best.empty()) return false;

    {
        json j = json::parse(best, nullptr, false);
        if (!j.is_object() || !j.contains("data") || !j["data"].is_array()) return false;
    }

    {
        json j = json::parse(best, nullptr, false);
        std::vector<ModHit> hits;
        for (auto& x : j["data"]) {
            ModHit h;
            long long id = x.value("id", 0LL);
            h.title     = x.value("name", std::string());
            h.desc      = x.value("summary", std::string());
            if (x.contains("logo") && x["logo"].is_object())
                h.iconUrl = x["logo"].value("thumbnailUrl", std::string());
            h.downloads = x.value("downloadCount", 0LL);
            if (id <= 0 || h.title.empty()) continue;
            h.slug = "cf:" + std::to_string(id);
            h.source = 1;   // CurseForge
            hits.push_back(h);
        }
        if (hits.empty()) {
            // ★ 带版本筛不出结果（如快照版没装模组）→ 去掉版本重试
            if (!mcVersion.empty()) {
                Log("[CF] 带版本筛选无结果，去掉版本重试");
                std::string qs2 = "?gameId=432&classId=6&pageSize=20&sortField=2&sortOrder=desc";
                if (!query.empty()) qs2 += "&searchFilter=" + UrlEncode(query);
                std::string url2 = "https://api.curseforge.com/v1/mods/search" + qs2;
                std::string ctype2 = "application/json";
                if (!g_cfg.cfApiKey.empty()) ctype2 += "\r\nx-api-key: " + g_cfg.cfApiKey;
                std::vector<unsigned char> d2; std::string e2;
                if (HttpRequest(url2, "GET", "", ctype2, d2, e2) && !d2.empty()) {
                    json j2 = json::parse(std::string(d2.begin(), d2.end()), nullptr, false);
                    if (j2.is_object() && j2.contains("data") && j2["data"].is_array()) {
                        for (auto& x : j2["data"]) {
                            ModHit h;
                            long long id = x.value("id", 0LL);
                            h.title     = x.value("name", std::string());
                            h.desc      = x.value("summary", std::string());
            if (x.contains("logo") && x["logo"].is_object())
                h.iconUrl = x["logo"].value("thumbnailUrl", std::string());
                            h.downloads = x.value("downloadCount", 0LL);
                            if (id <= 0 || h.title.empty()) continue;
                            h.slug = "cf:" + std::to_string(id);
                            h.source = 1;
                            hits.push_back(h);
                        }
                        Log("[CF] 去掉版本后拿到 " + std::to_string(hits.size()) + " 个");
                    }
                }
            }
        }
        if (hits.empty()) return false;
        { std::lock_guard<std::mutex> lk(g_modHitsMutex); g_modHits = hits; }
        return true;
    }
}

// ---------------- FetchModSearchThread ----------------
static void FetchModSearchThread(std::string q, int gen) {
    if (gen != g_modGen.load()) return;
    { std::lock_guard<std::mutex> lk(g_modHitsMutex); g_modHits.clear(); }
    g_modSel = -1;
    std::vector<ModHit> hits;   // 先收本地，最后一次性写入
    std::string mc = CurrentMcVersion();
    std::string loader = CurrentLoaderTag();

    // 来源：0=全部 1=Modrinth 2=CurseForge（与下拉顺序一致）
    const bool wantCF = (g_modSource == 2 || g_modSource == 0);
    const bool wantMR = (g_modSource == 1 || g_modSource == 0);

    if (wantCF) {
        if (FetchCurseForgeViaProxy(q, mc)) {
            g_modProg = 90;
            if (!wantMR) {   // 只要 CurseForge
                g_modState = 2;
                g_modProg = 100;
                if (g_hwnd) PostMessageW(g_hwnd, WM_APP_DONE, 0, 0);
                return;
            }
            // 「全部」模式：先收 CF 结果，继续查 Modrinth 并合并
            {
                std::lock_guard<std::mutex> lk(g_modHitsMutex);
                hits = g_modHits;
            }
            g_modProg = 50;
        } else if (!wantMR) {   // 只要 CF 但失败了
            g_cfFallback = true;
            g_modState = 3;
            return;
        }
    }

    // 分类：Modrinth 用 project_type 过滤
    // 0=mod 1=modpack 2=datapack 3=resourcepack 4=shader
    static const char* kModTypes[5] = { "mod", "modpack", "datapack", "resourcepack", "shader" };

    // ---------- 拼 URL ----------
    // 注意：facets 只能出现一次，多个条件要合并在一个 facets 数组里
    // 结构：[[project_type:X],[versions:Y],[categories:Z]]  这是「与」关系
    std::string base = "https://api.modrinth.com/v2/search?limit=20";

    std::string queryPart;
    if (!q.empty()) queryPart = "&query=" + UrlEncode(q);   // ★ 必须编码，中文/空格才能搜
    else            queryPart = "&index=downloads";          // 空搜索按下载量排

    bool isMod = (g_modCat == 0);
    if (!wantMR) {   // 只选了 CurseForge，跳过 Modrinth
        g_modState = 3;
        if (g_hwnd) PostMessageW(g_hwnd, WM_APP_DONE, 0, 0);
        return;
    }
    std::vector<std::string> urls;

    // 1) 最精确：类型 + MC 版本 + 加载器（仅 mod 类有加载器概念）
    if (isMod && !mc.empty()) {
        urls.push_back(base + queryPart +
            "&facets=%5B%5B%22project_type%3A" + std::string(kModTypes[g_modCat]) + "%22%5D%2C" +
            "%5B%22versions%3A" + mc + "%22%5D%2C" +
            "%5B%22categories%3A" + loader + "%22%5D%5D");
    }
    // 2) 退一步：类型 + 加载器
    if (isMod) {
        urls.push_back(base + queryPart +
            "&facets=%5B%5B%22project_type%3A" + std::string(kModTypes[g_modCat]) + "%22%5D%2C" +
            "%5B%22categories%3A" + loader + "%22%5D%5D");
    }
    // 3) 再退一步：只要类型
    urls.push_back(base + queryPart +
        "&facets=%5B%5B%22project_type%3A" + std::string(kModTypes[g_modCat]) + "%22%5D%5D");
    // 4) 兜底：完全不过滤（有搜索词时才有意义）
    if (!q.empty()) urls.push_back(base + queryPart);
    bool anyOk = false;
    bool anyOk_this = false;   // 本源是否拿到结果（不受已有 CF 数据影响）
    for (auto& url : urls) {
        std::vector<unsigned char> d; std::string e;
        g_modProg = 50;
        if (!HttpRequest(url, "GET", "", "", d, e)) continue;
        json j = json::parse(std::string(d.begin(), d.end()), nullptr, false);
        if (!(j.is_object() && j.contains("hits") && j["hits"].is_array())) continue;
        anyOk = true;
        anyOk_this = true;
        for (auto& h : j["hits"]) {
            ModHit m;
            m.slug      = h.value("slug", std::string());
            m.source    = 0;   // Modrinth
            m.title     = h.value("title", std::string());
            m.desc      = h.value("description", std::string());
            m.iconUrl   = h.value("icon_url", std::string());
            m.downloads = h.value("downloads", 0LL);
            if (!m.slug.empty()) hits.push_back(m);
        }
        g_modProg = 50;
    Log("[进度-模组] = 50");
        if (!anyOk_this) break;   // 本源拿到结果就停
    }
    if (gen != g_modGen.load()) {   // 已有更新的搜索，丢弃本次（但必须复位状态）
        if (g_modState.load() == 1) g_modState = 3;
        return;
    }
    // 按 slug 去重（CF + Modrinth 可能重复）
    {
        std::set<std::string> seen;
        std::vector<ModHit> uniq;
        for (auto& h : hits) if (seen.insert(h.slug).second) uniq.push_back(h);
        hits.swap(uniq);
    }
    { std::lock_guard<std::mutex> lk(g_modHitsMutex); g_modHits = std::move(hits); }
    g_modProg = anyOk ? 100 : 0;
    Log("[进度-模组] 完成");
    g_modState = anyOk ? 2 : 3;
    if (g_hwnd) PostMessageW(g_hwnd, WM_APP_DONE, 0, 0);
}
// ---------------- FetchModVersThread ----------------
static void FetchModVersThread(std::string slug, int gen) {
    std::vector<std::string> vNames;
    std::vector<ModFile>     vFiles;   // 先收在本地，最后一次性加锁写入
    g_modVerState = 1;
    g_modVerSel = -1;
    std::string mc = CurrentMcVersion();
    std::string loader = CurrentLoaderTag();
    // CurseForge 来源（slug = cf:<id>）：官方 API 优先，失败退回镜像
    if (slug.rfind("cf:", 0) == 0) {
        std::string id = slug.substr(3);
        Log("[CF版本] slug=" + slug + " id=" + id);

        // 探测可用 base（官方 API 带 Key）
        std::string curlBase;
        {
            std::string probe = "https://api.curseforge.com/v1/mods/" + id + "/files?pageSize=1";
            std::string ctype = "application/json";
            if (!g_cfg.cfApiKey.empty()) ctype += "\r\nx-api-key: " + g_cfg.cfApiKey;
            std::vector<unsigned char> pd; std::string pe;
            if (HttpRequest(probe, "GET", "", ctype, pd, pe) && !pd.empty())
                curlBase = "https://api.curseforge.com/v1";
        }
        if (curlBase.empty()) {
            static const char* kMirrors[] = {
                "https://api.curse.tools/v1/cf",
                "https://cf.mcim.moe/v1/cf",
                "https://mcim.bangbang93.com/v1/cf",
            };
            for (const char* m : kMirrors) {
                std::string p2 = std::string(m) + "/mods/" + id + "/files?pageSize=1";
                std::vector<unsigned char> d2; std::string e2;
                if (HttpRequest(p2, "GET", "", "", d2, e2) && !d2.empty()) { curlBase = m; break; }
            }
        }
        if (curlBase.empty()) curlBase = "https://api.curseforge.com/v1";

        // 分级：先带版本，无结果再不带版本
        std::string gv = NormalizeGameVersion(mc);
        std::vector<std::string> tries;
        if (!gv.empty()) tries.push_back(curlBase + "/mods/" + id + "/files?pageSize=50&gameVersion=" + UrlEncode(gv));
        tries.push_back(curlBase + "/mods/" + id + "/files?pageSize=50");

        std::string ctype = "application/json";
        if (!g_cfg.cfApiKey.empty() && curlBase.find("curseforge.com") != std::string::npos)
            ctype += "\r\nx-api-key: " + g_cfg.cfApiKey;

        for (auto& curl : tries) {
            Log("[CF版本] curl=" + curl);
            std::vector<unsigned char> cd; std::string ce;
            if (!HttpRequest(curl, "GET", "", ctype, cd, ce) || cd.empty()) continue;
            json cj = json::parse(std::string(cd.begin(), cd.end()), nullptr, false);
            if (!cj.is_object() || !cj.contains("data") || !cj["data"].is_array()) continue;

            for (auto& f2 : cj["data"]) {
                std::string fn = f2.value("fileName", std::string());
                std::string dl = f2.value("downloadUrl", std::string());
                std::string dn = f2.value("displayName", fn);
                if (dl.empty()) continue;
                ModFile mf; mf.url = dl; mf.name = fn;
                std::string gv0, ld0;
                if (f2.contains("gameVersions") && f2["gameVersions"].is_array()) {
                    for (auto& g : f2["gameVersions"]) {
                        if (!g.is_string()) continue;
                        std::string s = g.get<std::string>();
                        if (!s.empty() && s[0] >= '0' && s[0] <= '9') { if (gv0.empty()) gv0 = s; }
                        else if (ld0.empty()) ld0 = s;
                    }
                }
                mf.gver = gv0; mf.loader = ld0;
                mf.recommended = false;   // 稍后统一标记最佳
                // ★ 收集 required 依赖（前置模组）
                if (f2.contains("dependencies") && f2["dependencies"].is_array()) {
                    for (auto& dp : f2["dependencies"]) {
                        // CF: relationType 3 = RequiredDependency
                        if (dp.value("relationType", 0) != 3) continue;
                        ModDep md;
                        int mid = dp.value("modId", 0);
                        if (mid > 0) md.projectId = std::to_string(mid);
                        if (!md.projectId.empty()) mf.requiredDeps.push_back(md);
                    }
                }
                vNames.push_back(dn); vFiles.push_back(mf);
            }
            if (!vNames.empty()) break;
        }

        // ★ 只把「第一个匹配当前版本的」标为推荐
        for (size_t ri = 0; ri < vFiles.size(); ++ri) {
            if (!vFiles[ri].gver.empty() && (vFiles[ri].gver == gv || vFiles[ri].gver == mc)) { vFiles[ri].recommended = true; break; }
        }
        { std::lock_guard<std::mutex> lk(g_modVerMutex); g_modVerNames = vNames; g_modVerFiles = vFiles; }
        g_modVerState = vNames.empty() ? 3 : 2;
        Log("[CF版本] 拿到 " + std::to_string(vNames.size()) + " 个");
        if (g_hwnd) PostMessageW(g_hwnd, WM_APP_DONE, 0, 0);
        return;
    }

    std::string base = "https://api.modrinth.com/v2/project/" + slug + "/version";

    // 依次放宽：版本+加载器 -> 仅加载器 -> 全部
    std::vector<std::string> urls;
    if (!mc.empty())
        urls.push_back(base + "?game_versions=%5B%22" + NormalizeGameVersion(mc) + "%22%5D&loaders=%5B%22" + loader + "%22%5D");
    urls.push_back(base + "?loaders=%5B%22" + loader + "%22%5D");
    urls.push_back(base);

    bool anyOk = false;
    for (auto& url : urls) {
        std::vector<unsigned char> d; std::string e;
        g_modProg = 50;
        if (!HttpRequest(url, "GET", "", "", d, e)) continue;
        json j = json::parse(std::string(d.begin(), d.end()), nullptr, false);
        if (!j.is_array()) continue;
        anyOk = true;
        for (auto& v : j) {
            std::string name = v.value("version_number", v.value("name", std::string()));
            std::string fu, fnn;
            if (v.contains("files") && v["files"].is_array() && !v["files"].empty()) {
                fu  = v["files"][0].value("url", std::string());
                fnn = v["files"][0].value("filename", std::string());
            }
            if (!fu.empty()) {
                ModFile mf; mf.url = fu; mf.name = fnn;
                // 取第一个 MC 版本作为分组标签
                if (v.contains("game_versions") && v["game_versions"].is_array() && !v["game_versions"].empty())
                    mf.gver = v["game_versions"][0].get<std::string>();
                if (v.contains("loaders") && v["loaders"].is_array() && !v["loaders"].empty())
                    mf.loader = v["loaders"][0].get<std::string>();
                // 是否匹配当前实例
                bool gvOk = mf.gver.empty() || mf.gver == mc;
                bool ldOk = mf.loader.empty() || mf.loader == loader;
                mf.recommended = false;   // 稍后统一标记最佳
                // ★ 收集 required 依赖（前置模组）
                if (v.contains("dependencies") && v["dependencies"].is_array()) {
                    for (auto& dp : v["dependencies"]) {
                        // Modrinth: dependency_type = "required"
                        if (dp.value("dependency_type", std::string()) != "required") continue;
                        ModDep md;
                        md.projectId = dp.value("project_id", std::string());
                        if (!md.projectId.empty()) mf.requiredDeps.push_back(md);
                    }
                }
                vNames.push_back(name); vFiles.push_back(mf);
            }
        }
        if (!vNames.empty()) break;   // 有结果就停
    }
    if (gen != g_modVerGen.load()) {   // 期间又点了别的模组，丢弃（必须复位状态）
        if (g_modVerState.load() == 1) g_modVerState = 3;
        return;
    }
        // ★ 只把「第一个匹配当前版本的」标为推荐
        std::string gvc = NormalizeGameVersion(mc);   // Modrinth 也用降级版本
        for (size_t ri = 0; ri < vFiles.size(); ++ri) {
            if (!vFiles[ri].gver.empty() && (vFiles[ri].gver == gvc || vFiles[ri].gver == mc)) { vFiles[ri].recommended = true; break; }
        }
    // ★ 查询前置模组名称（只查有依赖的）
    {
        std::set<std::string> seen;
        for (auto& mf : vFiles) {
            if (mf.requiredDeps.empty()) continue;
            for (auto& dp : mf.requiredDeps) {
                if (!seen.insert(dp.projectId).second) continue;
                if (g_appClosing.load()) break;
                std::string u, nm;
                if (dp.projectId.size() < 12) {
                    // 纯数字 = CurseForge modId
                    u = "https://api.curseforge.com/v1/mods/" + dp.projectId;
                } else {
                    u = "https://api.modrinth.com/v2/project/" + dp.projectId;
                }
                std::vector<unsigned char> d; std::string e;
                std::string ct = "application/json";
                if (dp.projectId.size() < 12 && !g_cfg.cfApiKey.empty())
                    ct += "\r\nx-api-key: " + g_cfg.cfApiKey;
                if (HttpRequest(u, "GET", "", ct, d, e) && !d.empty()) {
                    json pj = json::parse(std::string(d.begin(), d.end()), nullptr, false);
                    if (pj.is_object()) {
                        if (pj.contains("data") && pj["data"].is_object())
                            nm = pj["data"].value("name", std::string());
                        else
                            nm = pj.value("title", pj.value("name", std::string()));
                    }
                }
                if (nm.empty()) nm = dp.projectId.substr(0, 8);
                dp.name = nm;
            }
        }
    }

        { std::lock_guard<std::mutex> lk(g_modVerMutex); g_modVerNames = vNames; g_modVerFiles = vFiles; }
    g_modVerState = (anyOk && !vNames.empty()) ? 2 : 3;
    if (g_hwnd) PostMessageW(g_hwnd, WM_APP_DONE, 0, 0);
}

// ---------------- InstallModVersionThread ----------------
static void InstallModVersionThread(std::string url, std::string fname, std::string targetDir) {
    // targetDir 为空则装到当前实例 mods 目录（兼容旧调用）
    g_dlBusy = true; g_dlCancel = false; g_dlBytes = 0;
    g_dlTarget = U8ToW(g_modDetailTitle);
    g_progState = 1; g_progTotal = 1; g_progCur = 0;
    SetStatus(L"正在下载模组…");

    std::error_code ec;
    fs::path dir = targetDir.empty() ? InstanceModsDir() : fs::path(fs::u8path(targetDir));
    fs::create_directories(dir, ec);
    std::string err;
    if (DownloadFile(url, dir / fs::u8path(fname), err)) {
        g_progCur = 1;
        SetStatus(L"已安装模组：" + U8ToW(fname));
        RefreshInstalledMods();
    } else {
        SetStatus(L"下载失败：" + U8ToW(err));
    }
    g_dlBusy = false; g_progState = 0;
    // ★ 退出下载视图：复位全局状态（和 install() 一致）
    TaskRefreshCounters();
    g_taskActive = false;
    g_launching = false;
    g_dlViewHidden = false;
    g_taskPaused = false;
    g_taskBytesPerSec = 0;
    if (g_hwnd) PostMessageW(g_hwnd, WM_APP_DONE, 0, 0);
}

// ---------------- InstallModThread ----------------
static void InstallModThread(std::string slug) {
    g_dlBusy = true; g_dlCancel = false; g_dlBytes = 0;
    g_dlTarget = U8ToW(slug);
    g_progState = 1; g_progCur = 0; g_progTotal = 0;
    SetStatus(L"正在获取模组版本…");

    std::string mc = CurrentMcVersion();
    std::string loader = CurrentLoaderTag();
    std::string url = "https://api.modrinth.com/v2/project/" + slug + "/version";
    if (!mc.empty()) url += "?game_versions=%5B%22" + mc + "%22%5D&loaders=%5B%22" + loader + "%22%5D";

    std::vector<unsigned char> d; std::string e;
    if (!HttpRequest(url, "GET", "", "", d, e)) {
        SetStatus(L"获取模组版本失败"); g_dlBusy = false; g_progState = 0;
        if (g_hwnd) PostMessageW(g_hwnd, WM_APP_DONE, 0, 0);
        return;
    }
    json j = json::parse(std::string(d.begin(), d.end()), nullptr, false);
    if (!j.is_array() || j.empty()) {
        SetStatus(L"没有适配当前版本的模组文件"); g_dlBusy = false; g_progState = 0;
        if (g_hwnd) PostMessageW(g_hwnd, WM_APP_DONE, 0, 0);
        return;
    }
    std::string fileUrl, fileName;
    if (j[0].contains("files") && j[0]["files"].is_array() && !j[0]["files"].empty()) {
        fileUrl  = j[0]["files"][0].value("url", std::string());
        fileName = j[0]["files"][0].value("filename", std::string());
    }
    if (fileUrl.empty()) {
        SetStatus(L"该版本没有可下载文件"); g_dlBusy = false; g_progState = 0;
        if (g_hwnd) PostMessageW(g_hwnd, WM_APP_DONE, 0, 0);
        return;
    }

    std::error_code ec;
    fs::path dir = InstanceModsDir();
    fs::create_directories(dir, ec);
    g_progTotal = 1; g_progCur = 0;
    std::string err;
    if (DownloadFile(fileUrl, dir / fs::u8path(fileName), err)) {
        g_progCur = 1;
        SetStatus(L"已安装模组：" + U8ToW(fileName));
        RefreshInstalledMods();
    } else {
        SetStatus(L"下载失败：" + U8ToW(err));
    }
    g_dlBusy = false; g_progState = 0;
    if (g_hwnd) PostMessageW(g_hwnd, WM_APP_DONE, 0, 0);
}

// ---------------- LoginThread ----------------
static void LoginThread(std::string srv, std::string user, std::string pass) {
    AuthResult r = YggdrasilLogin(srv, user, pass);
    if (r.ok) {
        CaptureActiveAccount();
        int accIdx = UpsertAccount("thirdparty", r.name, TrimSlash(srv), r.accessToken, r.uuid);
        g_cfg.activeAcc = accIdx;
        g_cfg.authType = "thirdparty";
        g_cfg.authServer = TrimSlash(srv);
        g_cfg.authToken = r.accessToken;
        g_cfg.authClientToken = r.clientToken;
        g_cfg.authUuid = r.uuid;
        g_cfg.authName = r.name;
        {
        std::string emb = ExtractEmbeddedAuthlib();
        if (!emb.empty()) {
            g_cfg.authlibPath = emb;
            Log("[内置] authlib-injector 已释放: " + emb);
        } else if (g_cfg.authlibPath.empty()) {
            g_cfg.authlibPath = DetectAuthlib();
        }
    }
        SaveConfig();
        SetStatus(L"登录成功：" + U8ToW(r.name));
        g_loginState = 2;
    } else {
        SetStatus(L"登录失败：" + U8ToW(r.err));
        g_loginState = 3;
    }
    PostMessageW(g_hwnd, WM_APP_LOGIN, 0, 0);
}

// ---------------- PickFolder ----------------
// ---------------- 资源管理器式文件夹选择（可定位初始目录） ----------------
static int CALLBACK BrowseInitProc(HWND hwnd, UINT msg, LPARAM /*lp*/, LPARAM lpData) {
    if (msg == BFFM_INITIALIZED && lpData)
        SendMessageW(hwnd, BFFM_SETSELECTIONW, TRUE, lpData);
    return 0;
}
static bool PickFolderAt(HWND owner, std::string& out, const std::string& title, const std::string& initDir) {
    std::wstring winit = U8ToW(initDir);
    BROWSEINFOW bi{};
    bi.hwndOwner = owner;
    bi.lpszTitle = title.empty() ? L"选择文件夹" : U8ToW(title).c_str();
    bi.ulFlags = BIF_RETURNONLYFSDIRS | BIF_NEWDIALOGSTYLE;
    if (!winit.empty()) { bi.lpfn = BrowseInitProc; bi.lParam = (LPARAM)winit.c_str(); }
    LPITEMIDLIST pidl = SHBrowseForFolderW(&bi);
    if (!pidl) return false;
    wchar_t path[MAX_PATH] = {0};
    bool ok = SHGetPathFromIDListW(pidl, path) != 0;
    CoTaskMemFree(pidl);
    if (ok) out = WToU8(path);
    return ok;
}

static bool PickFolder(HWND owner, std::string& out) {
    BROWSEINFOW bi{};
    bi.hwndOwner = owner;
    bi.lpszTitle = L"选择 .minecraft 目录";
    bi.ulFlags = BIF_RETURNONLYFSDIRS | BIF_NEWDIALOGSTYLE;
    LPITEMIDLIST pidl = SHBrowseForFolderW(&bi);
    if (!pidl) return false;
    wchar_t path[MAX_PATH] = {0};
    bool ok = SHGetPathFromIDListW(pidl, path) != 0;
    CoTaskMemFree(pidl);
    if (ok) out = WToU8(path);
    return ok;
}

// ---------------- PickJava ----------------
static bool PickJava(HWND owner, std::string& out) {
    wchar_t file[MAX_PATH] = {0};
    OPENFILENAMEW ofn{};
    ofn.lStructSize = sizeof(ofn);
    ofn.hwndOwner = owner;
    ofn.lpstrFile = file;
    ofn.nMaxFile = MAX_PATH;
    ofn.lpstrFilter = L"Java (javaw.exe)\0javaw.exe;java.exe\0所有文件\0*.*\0";
    ofn.Flags = OFN_FILEMUSTEXIST | OFN_PATHMUSTEXIST | OFN_NOCHANGEDIR;
    if (!GetOpenFileNameW(&ofn)) return false;
    out = WToU8(file);
    return true;
}


// ============================================================================
//  第八部分：账户与杂项封装
// ============================================================================
//  core_extra.cpp — 为 UI 层补充的封装函数
//  原 Win32 版这些逻辑散在 MainProc 里，这里收敛成可调用函数
// ============================================================================

// ---------------- 启动游戏（在工作线程里调用）----------------
void LaunchGame(std::string versionId) {
    // 原 LaunchThread 直接可用
    LaunchThread(versionId);
}

// ---------------- 微软登录（无参版本，给 UI 用）----------------
void MicrosoftLoginSimple() {
    MicrosoftLoginThread();
}

// ---------------- 模组启用 / 禁用 ----------------
void ToggleMod(const std::string& fileName, std::string& err) {
    fs::path dir = InstanceModsDir();
    std::error_code ec;

    const bool disabled = (fileName.size() > 13 &&
                           fileName.substr(fileName.size() - 13) == ".jar.disabled");
    const std::string target = disabled
        ? fileName.substr(0, fileName.size() - 9)      // 去掉 ".disabled"
        : (fileName + ".disabled");

    fs::rename(dir / fs::u8path(fileName), dir / fs::u8path(target), ec);
    if (ec) { err = "重命名失败：" + ec.message(); return; }

    RefreshInstalledMods();
    err.clear();
}

// ---------------- 删除模组 ----------------
bool DeleteMod(const std::string& fileName, std::string& err) {
    fs::path dir = InstanceModsDir();
    std::error_code ec;
    fs::remove(dir / fs::u8path(fileName), ec);
    if (ec) { err = "删除失败：" + ec.message(); return false; }
    RefreshInstalledMods();
    err.clear();
    return true;
}

// ---------------- 离线账户：新建或切换 ----------------
void CreateOfflineAccount(const std::string& name) {
    if (name.empty()) return;
    CaptureActiveAccount();

    int idx = UpsertAccount("offline", name, "", "", OfflineUUID(name));
    g_cfg.activeAcc = idx;
    g_cfg.authType  = "offline";
    g_cfg.playerName = name;
    g_cfg.authName  = name;
    g_cfg.authUuid  = OfflineUUID(name);
    g_cfg.authToken.clear();
    SaveConfig();
    Log("[账户] 已创建离线账户：" + name);
}

// ---------------- 第三方登录 ----------------
bool ThirdPartyLogin(const std::string& server, const std::string& user,
                     const std::string& pass, std::string& err) {
    AuthResult r = YggdrasilLogin(server, user, pass);
    if (!r.ok) { err = r.err.empty() ? "登录失败" : r.err; return false; }

    CaptureActiveAccount();
    int idx = UpsertAccount("thirdparty", r.name, TrimSlash(server), r.accessToken, r.uuid);
    g_cfg.activeAcc = idx;
    g_cfg.authType  = "thirdparty";
    g_cfg.authServer = TrimSlash(server);
    g_cfg.authToken = r.accessToken;
    g_cfg.authClientToken = r.clientToken;
    g_cfg.authUuid  = r.uuid;
    g_cfg.authName  = r.name;
    SaveConfig();
    err.clear();
    Log("[账户] 第三方登录成功：" + r.name);
    return true;
}

// ---------------- 切换激活账户 ----------------
void SelectAccount(int idx) {
    if (idx < 0 || idx >= (int)g_cfg.accounts.size()) return;
    CaptureActiveAccount();

    const Account& a = g_cfg.accounts[idx];
    g_cfg.activeAcc = idx;
    g_cfg.authType  = a.type;
    g_cfg.authName  = a.name;
    g_cfg.authUuid  = a.uuid;
    g_cfg.authToken = a.token;
    g_cfg.authServer = a.server;
    if (a.type == "offline") g_cfg.playerName = a.name;
    SaveConfig();
    Log("[账户] 切换到：" + a.name);
}

// ---------------- 删除账户 ----------------
void RemoveAccount(int idx) {
    if (idx < 0 || idx >= (int)g_cfg.accounts.size()) return;
    g_cfg.accounts.erase(g_cfg.accounts.begin() + idx);
    if (g_cfg.activeAcc >= (int)g_cfg.accounts.size()) g_cfg.activeAcc = (int)g_cfg.accounts.size() - 1;
    SaveConfig();
}

// ---------------- 刷新版本 + 选中默认 ----------------
// ★ 不在这里同步扫描：versions 目录在网络盘 / 移动硬盘上可能卡几秒，
//   放在 UI 线程就会让点「刷新」直接假死。改成后台线程扫描。
void ReloadVersions() {
    g_needScanVersions = true;
    if (g_appClosing.load()) return;
    if (g_scanWorker.exchange(true)) return;   // 已有扫描在跑
    std::thread([]() {
        try { std::locale::classic(); } catch (...) {}
        ScanVersions();
        g_scanWorker = false;
        g_needScanVersions = true;
    }).detach();
}

// ---------------- 设置 .minecraft 目录 ----------------
void SetGameDir(const std::string& dir) {
    if (dir.empty()) return;
    g_cfg.gameDir = dir;
    SaveConfig();
    ReloadVersions();
}


// ============================================================================
//  第九部分：界面实现与入口
// ============================================================================
// 布局要点：
//   子控件坐标必须转成绝对坐标（页面 x/y + 相对偏移），否则会错位到顶栏。
//   统一用 addTo(page, widget, relX, relY) 添加控件。
// ============================================================================

// ============================ 页面 ============================
enum UiPage { P_LAUNCH = 0, P_DOWNLOAD, P_USER, P_SETTINGS, P_COUNT };

static const char* kTabNames[P_COUNT] = { "启动", "下载", "用户", "设置" };

static UiPage g_curPage = P_LAUNCH;
static Fl_Double_Window* g_win = nullptr;
Overlay* g_overlay = nullptr;   // 沉浸式浮层（main 里创建）

class PageBase;
class PageUser;
static PageBase* doSwitch(UiPage p);
static void showAbout();
static void backFromAbout();
static void launchSelected();

// ============================ 通用辅助 ============================
static void addTo(Fl_Group* page, Fl_Widget* w, int relX, int relY) {
    if (!page || !w) return;
    // 页面创建时位于 (0,0)，子控件坐标即相对坐标
    w->position(relX, relY);
    page->add(w);
}
// 自绘圆角按钮
class RoundButton : public Fl_Button {
public:
    bool accent_;
    bool hidden_ = false;   // true 时不绘制、不响应
    bool pageHidden_ = false;   // 整页隐藏标志：FLTK show() 不会把它翻回来
    RoundButton(int X, int Y, int W, int H, const char* L, bool accent = false)
        : Fl_Button(X, Y, W, H, L), accent_(accent) {
        box(FL_NO_BOX);
    }
    void draw() override {
        if (hidden_ || pageHidden_) return;
        bool hot = (Fl::belowmouse() == this);
        bool on  = active();
        Fl_Color bg;
        if (accent_) bg = hot ? clr_accent() : clr_accent2();
        else         bg = hot ? clr_card_sel() : clr_card();
        fill_round_rect(x(), y(), w(), h(), 8, bg);
        draw_text_center(x(), y(), w(), h(), label() ? label() : "",
                         on ? clr_text() : clr_dim(), 15);
    }
    int handle(int e) override {
        if (hidden_ || pageHidden_) { if (Fl::focus() == this) Fl::focus(nullptr); return 0; }
        if (e == FL_ENTER || e == FL_LEAVE) { redraw(); return 1; }
        return Fl_Button::handle(e);
    }
};

// 圆角输入框
class RoundInput : public Fl_Input {
public:
    bool hidden_ = false;
    bool pageHidden_ = false;   // 整页隐藏标志：页面不可见时整页隐藏

    RoundInput(int X, int Y, int W, int H) : Fl_Input(X, Y, W, H, nullptr) {
        // ★ 用 FL_FLAT_BOX：FLTK 的内部边距/滚动计算依赖 box 类型，
        //   FL_NO_BOX 会让 dx() 算错，打字时内容被裁掉
        box(FL_FLAT_BOX);
        color(clr_inputbg());
        textcolor(clr_text());
        textfont(FL_HELVETICA);
        textsize(14);
        selection_color(clr_accent());
    }
    // ★ 必须重写 draw：原来只靠 position(-9999) 移出屏幕，
    //   但 FLTK 绘制子控件时会用内部坐标，框照样会被画出来
    //   （所以切到微软登录后，服务器/用户名输入框还留在屏幕上）。
    void draw() override {
        if (hidden_ || pageHidden_) return;
        Fl_Input::draw();
    }
    // 悬停/聚焦效果：只改背景色，不动绘制逻辑（避免破坏 FLTK 的边距计算）
    int handle(int e) override {
        if (hidden_ || pageHidden_) { if (Fl::focus() == this) Fl::focus(nullptr); return 0; }
        if (e == FL_ENTER || e == FL_LEAVE || e == FL_FOCUS || e == FL_UNFOCUS) {
            updateBg();
            redraw();
            return Fl_Input::handle(e);
        }
        return Fl_Input::handle(e);
    }
    // 根据悬停/聚焦状态切换背景色
    void updateBg() {
        bool hot = (Fl::belowmouse() == this);
        bool foc = (Fl::focus() == this);
        Fl_Color c = clr_inputbg();
        if (foc)      c = clr_card_sel();    // 聚焦：浅一档
        else if (hot) c = fl_rgb_color(48, 51, 58);   // 悬停：稍亮
        if (color() != c) color(c);
    }
};

// 圆角下拉框
class RoundChoice : public Fl_Choice {
public:
    RoundChoice(int X, int Y, int W, int H) : Fl_Choice(X, Y, W, H, nullptr) {
        box(FL_NO_BOX);
        color(clr_inputbg());
        textcolor(clr_text());
        textsize(14);
    }
    void draw() override {
        fill_round_rect(x(), y(), w(), h(), 6, clr_inputbg());
        // 画下拉箭头
        int ax = x() + w() - 18, ay = y() + h() / 2 - 2;
        fl_color(clr_dim());
        fl_begin_polygon();
        fl_vertex(ax - 5, ay);
        fl_vertex(ax + 5, ay);
        fl_vertex(ax, ay + 6);
        fl_end_polygon();
        // 文字
        const char* t = (value() >= 0 && text()) ? text(value()) : "";
        draw_text(x() + 10, y(), w() - 28, h(), t, clr_text(), 14);
    }
};

// ★ 浮层显示期间的「轻量 tick」：只推进启动进度、同步步骤，
//   不再让整窗（6 个页面）参与 60fps 重绘。
static void ui_tickOverlayOnly() {
    static int  lastStep = -1;
    static bool lastLaunching = false;
    static int  finishedTick = 0;
    static long long lastCur = -1, lastTot = -1;
    static size_t    lastOpLen = (size_t)-1;
    static int       lastDoneFlag = -1;
    if (!g_overlay) return;

    // 1) 崩溃：直接走错误浮层
    if (g_gameCrashed.exchange(false)) {
        std::string detail;
        { std::lock_guard<std::mutex> lk(g_crashMtx); detail = g_crashDetail; }
        g_overlay->showError("游戏启动失败", detail, g_gameExitCode.load());
        g_overlay->damage(FL_DAMAGE_ALL);
        g_launching = false;
        lastStep = -1;
        lastLaunching = false;
        finishedTick = 0;
        g_progStep = 0;
        return;
    }

    // 2) 步骤进度
    int sc = g_stepCur.load();
    if (sc != lastStep) { lastStep = sc; g_overlay->setStep(sc); }

    // 3) 启动完成判定：只有游戏窗口真的出现才算完成
    bool nowLaunching = g_launching.load();
    if (lastLaunching && !nowLaunching && g_progStep.load() >= 4 && g_gameShown.load()) {
        SetOp("游戏已启动");
        g_overlay->setDone();
        finishedTick = 0;
    }
    lastLaunching = nowLaunching;
    if (!nowLaunching && g_progStep.load() >= 4 && g_overlay->isDone()) {
        if (++finishedTick >= 12) {          // ≈1.4 秒后自动关闭
            finishedTick = 0;
            g_progStep = 0;
        }
    }

    // 4) 只在进度/文字真的变了才重绘
    long long cc = g_progCur.load(), tt = g_progTotal.load();
    size_t    ol;
    { std::lock_guard<std::mutex> lk(g_opMtx); ol = g_opText.size(); }
    int df = g_overlay->isDone() ? 1 : 0;
    if (cc != lastCur || tt != lastTot || ol != lastOpLen || df != lastDoneFlag) {
        lastCur = cc; lastTot = tt; lastOpLen = ol; lastDoneFlag = df;
        g_overlay->damage(FL_DAMAGE_ALL);
    }
}
// ============================ 标签按钮 ============================
// ============================ 自制标题栏按钮 ============================
// 无边框窗口的最小化 / 关闭（画在顶栏右侧）
// ★ 全局悬停跟踪：FLTK 的 FL_ENTER/FL_LEAVE 在无边框窗口下不可靠，
//   改用「鼠标坐标 + 部件矩形」统一判定，保证同一时刻只有一个部件是 hot。
static Fl_Widget* g_hoverWidget = nullptr;

// 前置声明（UpdateHover 定义在按钮类之前，需要这些符号）
// ============================ 下载指示器（顶栏）============================
// 下载进行中时显示在顶栏，实时显示速度，点击跳到下载页。
class DownloadPill;
extern DownloadPill* g_dlPill;

class DownloadPill : public Fl_Widget {
public:
    DownloadPill(int X, int Y, int W, int H) : Fl_Widget(X, Y, W, H) {}
    void draw() override {
        if (!g_launching.load() && !g_taskActive.load()) return;

        // 汇总
        double spd = (double)g_taskBytesPerSec.load();
        int done = g_taskDoneCnt.load(), total = g_taskTotalCnt.load();
        char sp[32] = "...";
        if (spd >= 1048576)   snprintf(sp, sizeof(sp), "%.1f MB/s", spd / 1048576.0);
        else if (spd >= 1024) snprintf(sp, sizeof(sp), "%.1f KB/s", spd / 1024.0);
        else if (spd > 0)     snprintf(sp, sizeof(sp), "%.0f B/s", spd);

        bool hot = (g_hoverWidget == (Fl_Widget*)this);
        fill_round_rect(x(), y() + 10, w(), h() - 20, 8, hot ? clr_card_sel() : clr_card());

        // 小圆点（转动效果用时间）
        int cx = x() + 16, cy = y() + h() / 2;
        fl_color(clr_ok());
        fl_pie(cx - 5, cy - 5, 10, 10, 0, 360);

        // 文字：速度 + 计数
        std::string txt = std::string(sp) + "  " +
                          std::to_string(done) + "/" + std::to_string(total);
        draw_text(x() + 30, y() + 10, w() - 36, h() - 20, txt.c_str(), clr_text(), 12);
    }
    int handle(int e) override {
        if (e == FL_ENTER || e == FL_LEAVE) { redraw(); return 1; }
        if (e == FL_RELEASE) {
            g_dlViewHidden = false;   // 恢复下载界面
            if (g_curPage != P_DOWNLOAD) doSwitch(P_DOWNLOAD);
            redraw();
            return 1;
        }
        if (e == FL_PUSH) return 1;
        return Fl_Widget::handle(e);
    }
};

class CaptionBtn;
extern CaptionBtn* g_btnMin;
extern CaptionBtn* g_btnClose;
extern Fl_Widget*  g_tabBtn[8];
extern int         g_tabCount;
static void UpdateHover() {
    // ★ 用真实鼠标位置（定时器调用时没有 event 坐标）
    POINT cp{ -1, -1 };
    GetCursorPos(&cp);
    HWND hw = (HWND)fl_xid(g_win);
    if (hw) {
        if (!IsWindowVisible(hw) || IsIconic(hw)) cp = { -1, -1 };
        else ScreenToClient(hw, &cp);
    }
    int mx = cp.x, my = cp.y;
    Fl_Widget* hit = nullptr;
    // 优先判定标题栏的两个按钮
    for (Fl_Widget* w : { (Fl_Widget*)g_btnMin, (Fl_Widget*)g_btnClose }) {
        if (!w) continue;
        if (mx >= w->x() && mx < w->x() + w->w() && my >= w->y() && my < w->y() + w->h()) {
            hit = w; break;
        }
    }
    if (!hit) {
        for (int t = 0; t < g_tabCount; ++t) {
            Fl_Widget* w = g_tabBtn[t];
            if (!w) continue;
            if (mx >= w->x() && mx < w->x() + w->w() && my >= w->y() && my < w->y() + w->h()) {
                hit = w; break;
            }
        }
    }
    // 诊断日志
    {
        static Fl_Widget* lastDbg = (Fl_Widget*)-1;
        static int dbgN = 0;
        if (hit != lastDbg || (++dbgN % 60) == 0) {
            lastDbg = hit;
            Log("[hover] mouse=(" + std::to_string(mx) + "," + std::to_string(my) + ")" +
                " hit=" + (hit ? ("0x" + std::to_string((long long)(intptr_t)hit)) : std::string("null")) +
                " cur=" + (g_hoverWidget ? ("0x" + std::to_string((long long)(intptr_t)g_hoverWidget)) : std::string("null")));
        }
    }
    if (hit != g_hoverWidget) {
        Fl_Widget* old = g_hoverWidget;
        g_hoverWidget = hit;
        if (old) old->redraw();
        if (hit) hit->redraw();
        // ★ 底层强制重绘：无边框窗口下 redraw()/flush() 不一定触发 WM_PAINT
        HWND hw = (HWND)fl_xid(g_win);
        if (hw) {
            RECT r1;
            GetClientRect(hw, &r1);
            r1.bottom = 66;   // 整个顶栏
            InvalidateRect(hw, &r1, FALSE);
            UpdateWindow(hw);
        }
        Fl::flush();
    }
}

// ============================ 最小化动画 ============================
// WS_POPUP 窗口没有系统最小化动画，自己在窗口与任务栏按钮之间做缩放淡出。
static void AnimateMinimize(HWND hw) {
    if (!hw || IsIconic(hw)) { ShowWindow(hw, SW_MINIMIZE); return; }

    RECT wr; GetWindowRect(hw, &wr);
    int sx = wr.left, sy = wr.top;
    int sw = wr.right - wr.left, sh = wr.bottom - wr.top;
    if (sw <= 0 || sh <= 0) { ShowWindow(hw, SW_MINIMIZE); return; }

    // 目标点：任务栏上本窗口按钮的位置
    HWND tray = FindWindowW(L"Shell_TrayWnd", nullptr);
    HWND tray2 = FindWindowW(L"Shell_SecondaryTrayWnd", nullptr);
    POINT dst{ sw / 2, sh };
    if (tray && IsWindowVisible(tray)) {
        RECT tr; GetWindowRect(tray, &tr);
        // 任务栏在上方 → 收起到顶部中间；否则收到下方
        dst.x = (tr.left + tr.right) / 2;
        dst.y = (tr.top > wr.top + sh / 2) ? tr.top : tr.bottom;
        // 换算成窗口左上角坐标（让窗口中心落在任务栏中点）
        dst.x -= sw / 2;
        dst.y -= sh;
    } else if (tray2) {
        RECT tr; GetWindowRect(tray2, &tr);
        dst.x = (tr.left + tr.right) / 2 - sw / 2;
        dst.y = tr.top - sh;
    } else {
        dst.x = sx; dst.y = sy + sh;   // 兜底：向下收起
    }

    const int STEPS = 12;
    for (int i = 1; i <= STEPS; ++i) {
        double t = (double)i / STEPS;
        double e = t * t;   // 缓入
        int x = (int)(sx + (dst.x - sx) * e);
        int y = (int)(sy + (dst.y - sy) * e);
        int w = (int)(sw * (1.0 - e * 0.88));
        int h = (int)(sh * (1.0 - e * 0.88));
        if (w < 40) w = 40;
        if (h < 30) h = 30;
        SetWindowPos(hw, nullptr, x, y, w, h, SWP_NOZORDER | SWP_NOACTIVATE);
        // 越靠后越透明
        BYTE alpha = (BYTE)(255 - 200 * e);
        SetLayeredWindowAttributes(hw, 0, alpha, LWA_ALPHA);
        UpdateWindow(hw);
        Sleep(14);
    }
    // 收尾：还原尺寸（下次显示时位置正确）并最小化
    SetLayeredWindowAttributes(hw, 0, 255, LWA_ALPHA);
    SetWindowPos(hw, nullptr, sx, sy, sw, sh, SWP_NOZORDER | SWP_NOACTIVATE);
    ShowWindow(hw, SW_MINIMIZE);
}

class CaptionBtn : public Fl_Widget {
public:
    enum Kind { MIN_BTN, CLOSE_BTN };
    CaptionBtn(int X, int Y, int W, int H, Kind k) : Fl_Widget(X, Y, W, H), kind_(k) {}

    void draw() override {
        bool hot = (g_hoverWidget == (Fl_Widget*)this);
        { static int d=0; if ((++d % 40)==0) Log("[draw] caption hot=" + std::string(hot?"1":"0") + " selftag"); }
        // 兜底：直接用 GetCursorPos 查真实鼠标位置（Fl::event_x 可能是旧值）
        if (hot) {
            POINT cp{ 0, 0 };
            GetCursorPos(&cp);
            HWND hw = (HWND)fl_xid(g_win);
            if (hw) ScreenToClient(hw, &cp);
            else cp = { -1, -1 };
            if (cp.x < x() || cp.x >= x() + w() || cp.y < y() || cp.y >= y() + h()) hot = false;
        }
        if (hot) {
            // 关闭悬停=红色，最小化悬停=灰
            fill_round_rect(x() + 2, y() + 2, w() - 4, h() - 4, 6,
                kind_ == CLOSE_BTN ? fl_rgb_color(200, 60, 60) : fl_rgb_color(60, 64, 74));
        }
        fl_color(hot && kind_ == CLOSE_BTN ? FL_WHITE : clr_dim());
        fl_line_style(FL_SOLID, 1);
        int cx = x() + w() / 2, cy = y() + h() / 2;
        if (kind_ == MIN_BTN) {
            fl_line(cx - 5, cy + 4, cx + 5, cy + 4);           // 横线
        } else {
            fl_line(cx - 5, cy - 5, cx + 5, cy + 5);           // ×
            fl_line(cx + 5, cy - 5, cx - 5, cy + 5);
        }
        fl_line_style(0);
    }

    int handle(int e) override {
        if (e == FL_ENTER || e == FL_LEAVE) { redraw(); return 1; }
        if (e == FL_PUSH) return 1;
        if (e == FL_RELEASE) {
            HWND hw = (HWND)fl_xid(g_win);
            if (kind_ == MIN_BTN) ShowWindow(hw, SW_MINIMIZE);   // 系统原生动画
            else                  PostMessageW(hw, WM_CLOSE, 0, 0);
            return 1;
        }
        return Fl_Widget::handle(e);
    }
private:
    Kind kind_;
};

class TabButton : public Fl_Button {
public:
    TabButton(int X, int Y, int W, int H, const char* L, int idx)
        : Fl_Button(X, Y, W, H, L), idx_(idx) {
        box(FL_NO_BOX);
    }
    void draw() override {
        bool active = ((int)g_curPage == idx_);
        // ★ 用实际鼠标坐标判断悬停（Fl::belowmouse 在重绘/焦点切换时会残留旧值，
        //   曾导致两个标签同时高亮）
        bool hot = (g_hoverWidget == (Fl_Widget*)this);
        // 兜底：用真实鼠标位置核对（防止状态残留导致误亮）
        if (hot) {
            POINT cp{ 0, 0 };
            GetCursorPos(&cp);
            HWND hw = (HWND)fl_xid(g_win);
            if (hw) ScreenToClient(hw, &cp);
            else cp = { -1, -1 };
            if (cp.x < x() || cp.x >= x() + w() || cp.y < y() || cp.y >= y() + h()) hot = false;
        }
        int a = anim();   // 0..40 的动画进度

        // 选中：蓝底；悬停：浅灰；普通：深灰
        if (active) {
            fill_round_rect(x(), y(), w(), h(), 8, clr_accent2());
        } else if (hot) {
            fill_round_rect(x(), y(), w(), h(), 8, clr_card_sel());
        } else {
            fill_round_rect(x(), y(), w(), h(), 8, clr_card());
        }

        draw_text_center(x(), y(), w(), h(), label() ? label() : "",
                         active ? FL_WHITE : clr_dim(), active ? 15 : 14);
    }

    // 动画进度：切换到这里时 0→40，用于底部指示条滑入
    int anim() {
        if (anim_ < 0) return 0;
        return anim_ > 40 ? 40 : anim_;
    }
    void startAnim() { anim_ = 0; }
    void tickAnim() { if (anim_ >= 0 && anim_ < 40) anim_ += 4; }

    int handle(int e) override {
        if (e == FL_PUSH) {
            if ((int)g_curPage != idx_) {
                doSwitch((UiPage)idx_);
                startAnim();
            }
            return 1;
        }
        if (e == FL_ENTER || e == FL_LEAVE) { redraw(); return 1; }
        return Fl_Button::handle(e);
    }
private:
    int idx_;
    int anim_ = -1;   // -1 = 未播动画
};

// ============================ 页面基类 ============================
class PageBase : public Fl_Group {
public:
    // ---------- 统一滚动支持 ----------
    // 每个页面声明自己的「内容总高度」；窗口比它矮时自动出现滚动条，
    // 滚轮/拖动都走这里，子类只要重写 contentHeight() 和 drawContent()。
    int pageScroll = 0;

    explicit PageBase(int W, int H) : Fl_Group(0, 0, W, H) {
        box(FL_NO_BOX);
        color(clr_bg());
    }
    // ---------- 切换动画 ----------
    // 用「内容从上方滑入」代替透明度动画（FLTK 基础层无 alpha，点阵填充会拖死渲染）
    int fadeT = 12;
    static const int FADE_MAX = 12;

    void startFade() { fadeT = 0; redraw(); }
    bool tickFade() {
        // ★ 保证一定收敛：每次必推进，且到顶就锁死在 FADE_MAX
        if (fadeT >= FADE_MAX) { fadeT = FADE_MAX; return false; }
        fadeT += 4;
        if (fadeT >= FADE_MAX) {
            fadeT = FADE_MAX;
            redraw();
            return false;   // 本帧结束后不再请求下一帧
        }
        redraw();
        return true;
    }
    // 页面内容需要向下偏移多少（动画期间从 -14 滑到 0）
    int slideOffset() const {
        if (fadeT >= FADE_MAX) return 0;
        return -(FADE_MAX - fadeT) * 14 / FADE_MAX;
    }
    void drawFadeOverlay() { /* 不再使用点阵遮罩 */ }
    virtual void refresh() {}
    virtual void onShown() {}
    virtual void onHidden() {}

    // 子类返回「内容需要多高」；返回 0 表示不需要滚动（自适应即可）
    virtual int contentHeight() { return 0; }

    int maxPageScroll() {
        int ch = contentHeight();
        if (ch <= 0) return 0;
        int v = h() - contentHeight();
        return v < 0 ? -v : 0;
    }

    void clampPageScroll() {
        int m = maxPageScroll();
        if (pageScroll < 0) pageScroll = 0;
        if (pageScroll > m) pageScroll = m;
    }

    // 画右侧滚动条（各页面在 draw() 末尾调用）
    void drawPageScrollbar() {
        int m = maxPageScroll();
        if (m <= 0) return;
        int vis = h();
        int ch = contentHeight();
        int barH = vis * vis / ch;
        if (barH < 30) barH = 30;
        int barY = y() + (vis - barH) * pageScroll / m;
        fill_round_rect(x() + w() - 10, barY, 6, barH, 3, clr_card_sel());
    }

    // 统一的滚轮处理（子类在 handle 里先调用它）
    bool handlePageWheel(int e, int dy) {
        if (e != FL_MOUSEWHEEL) return false;
        if (maxPageScroll() <= 0) return false;
        pageScroll += dy * 48;   // FLTK: 向下滚 dy>0
        clampPageScroll();
        redraw();
        return true;
    }

    // ---------- 滚动条拖动 ----------
    bool draggingPageBar = false;

    // 滚动条矩形（供绘制和命中复用）
    bool pageBarRect(int& bx, int& by, int& bw, int& bh) {
        int m = maxPageScroll();
        if (m <= 0) return false;
        int vis = h();
        int ch = contentHeight();
        bh = vis * vis / ch;
        if (bh < 30) bh = 30;
        bw = 6;
        bx = x() + w() - 10;
        by = y() + (vis - bh) * pageScroll / m;
        return true;
    }

    // 拖动滚动条：返回 true 表示本次事件已被消费
    bool handlePageBar(int e, int mx, int my) {
        int m = maxPageScroll();
        if (m <= 0) { draggingPageBar = false; return false; }

        int bx, by, bw, bh;
        if (!pageBarRect(bx, by, bw, bh)) return false;

        if (e == FL_PUSH && Fl::event_button() == FL_LEFT_MOUSE) {
            // 扩大命中区（左右各 6px，方便点中）
            if (mx >= bx - 6 && mx <= bx + bw + 6 && my >= by - 4 && my <= by + bh + 4) {
                draggingPageBar = true;
                // 点击滚动条空白处直接跳到该位置
                if (my < by || my > by + bh) {
                    int rel = my - y() - bh / 2;
                    int avail = h() - bh;
                    if (avail > 0) {
                        pageScroll = rel * m / avail;
                        clampPageScroll();
                        redraw();
                    }
                }
                return true;
            }
            return false;
        }
        if (draggingPageBar && (e == FL_DRAG || e == FL_MOVE)) {
            int rel = my - y() - bh / 2;
            int avail = h() - bh;
            if (avail > 0) {
                pageScroll = rel * m / avail;
                clampPageScroll();
                redraw();
            }
            return true;
        }
        if (draggingPageBar && e == FL_RELEASE) {
            draggingPageBar = false;
            redraw();
            return true;
        }
        return false;
    }

    // ==================== 通用滚动基建 ====================
    // 思路：不改子类里成百上千处 y()+N，而是给页面一个「内容原点 cy()」，
    // 子类只需把 draw() 和 handle() 包在 drawScrollBegin()/drawScrollEnd() 里，
    // 内部所有基于 y() 的坐标自动跟着 pageScroll 平移。
    //
    // 用法（子类）：
    //   void draw() override {
    //       fill_round_rect(x(), y(), w(), h(), 0, clr_bg());
    //       drawScrollBegin();          // 开启裁剪 + 平移
    //       ... 原有绘制代码不变 ...
    //       drawScrollEnd();            // 结束裁剪
    //       drawPageScrollbar();        // 画滚动条
    //   }
    int savedY_ = 0;

    void drawScrollBegin() {
        if (maxPageScroll() <= 0) { savedY_ = y(); return; }   // 不需要滚动就零开销
        fl_push_clip(x(), y(), w(), h());
        savedY_ = y();
        fl_push_matrix();
        fl_translate(0, -pageScroll);
    }

    void drawScrollEnd() {
        if (maxPageScroll() <= 0) return;   // 与 begin 对称
        fl_pop_matrix();
        fl_pop_clip();
    }

    // handle 里把鼠标坐标换算回「内容坐标」
    int scrollAdjustedY(int my) const { return my + pageScroll; }

    // 临时把鼠标坐标偏移成内容坐标，供 handle 里原有的命中判断直接复用
    // （FLTK 没有「改鼠标坐标」的接口，所以子类用 my() 代替 Fl::event_y()）
    int my() const { return Fl::event_y() + pageScroll; }
    int mx() const { return Fl::event_x(); }
};

static PageBase* g_pages[P_COUNT] = { nullptr };
static PageBase* g_aboutPage = nullptr;

// 显示/隐藏页面时连子控件一起处理，否则隐藏页的输入框会浮在上面挡住标签
static void setPageVisible(Fl_Group* pg, bool on) {
    if (!pg) return;
    if (on) {
        for (int i = 0; i < pg->children(); ++i) {
            Fl_Widget* c = pg->child(i);
            if (auto* ri = dynamic_cast<RoundInput*>(c)) ri->pageHidden_ = false;
            else if (auto* rb = dynamic_cast<RoundButton*>(c)) rb->pageHidden_ = false;
            else c->show();
        }
        pg->show();
        if (auto* pb = dynamic_cast<PageBase*>(pg)) pb->onShown();
    } else {
        for (int i = 0; i < pg->children(); ++i) {
            Fl_Widget* c = pg->child(i);
            if (auto* ri = dynamic_cast<RoundInput*>(c)) ri->pageHidden_ = true;
            else if (auto* rb = dynamic_cast<RoundButton*>(c)) rb->pageHidden_ = true;
            else c->hide();
        }
        pg->hide();
        if (auto* pb = dynamic_cast<PageBase*>(pg)) pb->onHidden();
    }
}

class PageSettings;   // 前置声明
static void (*g_resetSettings)() = nullptr;   // 切页后复位设置页状态

static PageBase* doSwitch(UiPage p) {
    if ((int)p >= P_COUNT) return nullptr;
    g_curPage = p;
    g_page = (Page)p;
    for (int i = 0; i < P_COUNT; ++i) {
        if (!g_pages[i]) continue;
        if (i == (int)p) {
            setPageVisible(g_pages[i], true);
            g_pages[i]->refresh();
            g_pages[i]->startFade();   // 切换时淡入
        }
        else             setPageVisible(g_pages[i], false);
    }
    if (g_aboutPage) setPageVisible(g_aboutPage, false);
    if (g_win) { g_win->redraw(); }

    return g_pages[p];
}

static void showAbout() {
    for (int i = 0; i < P_COUNT; ++i) if (g_pages[i]) setPageVisible(g_pages[i], false);
    if (g_aboutPage) { setPageVisible(g_aboutPage, true); g_aboutPage->refresh(); g_aboutPage->redraw(); }
    if (g_win) g_win->redraw();
}

static void backFromAbout() {
    if (g_aboutPage) setPageVisible(g_aboutPage, false);
    doSwitch(P_SETTINGS);
}
static void launchSelected() {
    if (g_launching) return;
    if (g_selVersion < 0 || g_selVersion >= (int)g_versions.size()) {
        SetStatus(L"请先选择一个实例");   // 不弹系统框，底部提示即可
        if (g_win) g_win->redraw();
        return;
    }
    const std::string ver = g_versions[g_selVersion];
    g_cancelLaunch = false;      // ★ 必须在起线程之前清掉上一次的取消标志
    g_gameShown = false;
    g_overlayDoneTick = 0;
    g_launching = true;
    if (g_overlay) g_overlay->show(ver);
    // ★ 先把浮层画出来再起后台线程：否则线程抢在首帧前就跑完/失败，
    //   浮层短暂显示后又要重绘，看起来像闪烁 + 卡顿。
    if (g_win) Fl::flush();
    std::thread([ver]() { LaunchThread(ver); }).detach();
}

static const int LP_LEFT = 300;

//  布局仿原 Win32 版：
//    左侧侧边栏（实例卡片列表）  中间信息区  右下角启动按钮 + 右侧向上箭头


// ============================ 启动页 ============================
//  左侧导航栏（仿设置页）：启动游戏 / 实例
//  实例页里可以对每个实例管理模组（启用/禁用/删除）
static const int LP_SIDEBAR = 300;

// ============================ 启动页 ============================
//  左侧导航栏（仿设置页）：启动游戏 / 实例
//  实例页：每个实例是一张卡片，右侧有「设置」按钮
//          点设置 → 该实例的设置面板，里面可以管理模组

class PageLaunch;
static PageLaunch* pageLaunch = nullptr;   // ★ 前置声明（供类内回调用）
// ============================ 启动页 ============================
//  左侧导航栏（仿设置页）：启动游戏 / 实例
//  实例页：卡片直接由 PageLaunch::draw() 绘制，点击由 handle() 处理
//         （不用 RowList 子控件，避免两层事件拦截导致点击失灵）

class PageLaunch : public PageBase {
public:
    int subTab = 0;            // 0=启动游戏 1=实例
    std::string detailVid_ = "";               // ★ 正在看哪个实例的详情（用版本ID定位，不用下标）
    mutable std::recursive_mutex detailMtx_;    // ★ 保护 modsCache_ / pending 状态
    int cardScroll = 0;        // 卡片列表滚动
    std::vector<std::string> modsCache_;
    std::vector<int> modCounts_;            // -1=未统计；索引与 g_versions 对齐
    std::set<int>    modCountPending_;      // 正在后台统计的实例下标
    std::atomic<long> loadSeq_{0};          // ★ 详情页模组加载的序号，用来作废过期回调
    RoundButton* btnRefresh = nullptr;

    static const int CARD_H = 96;
    static const int CARD_GAP = 6;

    PageLaunch(int W, int H) : PageBase(W, H) {
        // 纯自绘页面，不加任何子控件（除了刷新按钮）
        btnRefresh = new RoundButton(0, 0, 90, 30, "刷新");
        btnRefresh->callback([](Fl_Widget*, void* d) {
            auto* self = (PageLaunch*)d;
            // ★ 不再同步 ScanVersions()：ReloadVersions() 已经会派后台线程扫描，
            //   原来这里又调一次同步扫描，点「刷新」等于把整盘遍历跑在 UI 线程上。
            ReloadVersions();
            self->detailVid_.clear();
            self->syncVisibility();
            self->cardScroll = 0;
            self->modsCache_.clear();
            self->modCounts_.clear();
            self->modCountPending_.clear();
            self->kickModCounts();
            self->redraw();
            SetStatus(L"已刷新");
        }, this);
        addTo(this, btnRefresh, LP_SIDEBAR + 20, 14);

        end();
        refresh();
        subTab = 0;
        syncVisibility();
    }

    void resize(int X, int Y, int W, int H) override {
        PageBase::resize(X, Y, W, H);
        if (btnRefresh) btnRefresh->resize(X + LP_SIDEBAR + 20, Y + 14, 90, 30);
    }

    void syncVisibility() {
        // 刷新按钮只在「实例列表」显示，详情页隐藏
        if (btnRefresh) btnRefresh->hidden_ = (subTab != 1 || !detailVid_.empty());
        redraw();
    }

    // 后台统一统计所有实例的模组数（单线程顺序跑，只读磁盘；结果回到 UI 线程写缓存）
    struct KickReq {
        std::vector<int> res;
        std::atomic<bool> ready{false};
    };
    static std::atomic<bool>& kickRunning() { static std::atomic<bool> r{false}; return r; }
    static void kickPoll(void* u) {
        auto* rr = (KickReq*)u;
        if (!rr) return;
        if (!rr->ready.load(std::memory_order_acquire)) {
            Fl::repeat_timeout(0.05, kickPoll, rr);
            return;
        }
        kickRunning().store(false);
        auto* pg = pageLaunch;
        if (pg) {
            { std::lock_guard<std::recursive_mutex> lk(pg->detailMtx_);
              if (pg->modCounts_.size() != rr->res.size())
                  pg->modCounts_.assign(rr->res.size(), -1);
              for (size_t i = 0; i < rr->res.size() && i < pg->modCounts_.size(); ++i)
                  pg->modCounts_[i] = rr->res[i];
              pg->modCountPending_.clear(); }
            if (pg->subTab == 1) pg->redraw();
        }
        delete rr;
    }
    void kickModCounts() {
        if (kickRunning().exchange(true)) return;
        std::vector<std::string> vers;
        { std::lock_guard<std::mutex> lk(g_versionsMtx); vers = g_versions; }
        auto* req = new KickReq();
        req->res.assign(vers.size(), -1);
        std::thread([req, vers]() {
            for (size_t i = 0; i < vers.size(); ++i)
                try { req->res[i] = (int)ListModsOf(vers[i]).size(); } catch (...) { req->res[i] = 0; }
            req->ready.store(true, std::memory_order_release);
        }).detach();
        Fl::add_timeout(0.05, kickPoll, req);
    }

    void setTab(int i) {
        if (subTab == i) return;
        subTab = i;
        if (subTab != 1) { detailVid_.clear(); modsCache_.clear(); cardScroll = 0; loadSeq_.fetch_add(1); }
        if (subTab == 1) kickModCounts();
        syncVisibility();
    }

    std::string curVersionId() const {
        std::lock_guard<std::mutex> lk(g_versionsMtx);
        if (g_selVersion >= 0 && g_selVersion < (int)g_versions.size())
            return g_versions[g_selVersion];
        return "";
    }
    void refresh() override {
        // ★ 懒加载：modCounts 只在版本数变化时重建（避免每次切页都遍历目录）
        size_t vn = 0;
        { std::lock_guard<std::mutex> lk(g_versionsMtx); vn = g_versions.size(); }
        { std::lock_guard<std::recursive_mutex> lk(detailMtx_);
          if (modCounts_.size() != vn) {
              modCounts_.assign(vn, -1);   // -1 = 未统计
              modCountPending_.clear();
          }
          if (detailVid_.empty()) modsCache_.clear(); }
        if (subTab == 1) kickModCounts();
        redraw();
    }
    // 取某实例的模组数（-1 表示还没统计）
    // ★ 绝对不能在 draw() 里扫盘：原来每次绘制都对每个实例做一次
    //   ListModsOf()（目录遍历 + 每个文件一次 stat）。实例一多、
    //   或者 MC 目录在机械盘上，整帧就要几十毫秒到几百毫秒，
    //   取消浮层后立刻重绘就会「界面回来了但卡住不动」。
    //   现在只读缓存，缺的交给后台线程补，回来再重绘。
    int modCountOf(int i) {
        std::lock_guard<std::recursive_mutex> lk(detailMtx_);
        if (i < 0 || i >= (int)modCounts_.size()) return 0;
        return modCounts_[i] < 0 ? 0 : modCounts_[i];
    }

    // 后台读取某实例的模组列表（详情页用），回来再重绘
    // ---------- 详情页状态（用版本ID定位，不保存下标）----------
    bool detailActive() const { return !detailVid_.empty(); }

    void showDetail(const std::string& vid) {
        {
            std::lock_guard<std::recursive_mutex> lk(detailMtx_);
            detailVid_ = vid;
            modsCache_ = ListModsSafe(vid);
        }
        syncVisibility();   // 隐藏「刷新」按钮
        loadModsAsync(detailVid_);
        redraw();
    }

    void closeDetail() {
        {
            std::lock_guard<std::recursive_mutex> lk(detailMtx_);
            detailVid_.clear();
            modsCache_.clear();
        }
        loadSeq_.fetch_add(1);      // 作废还在跑的后台加载结果
        syncVisibility();           // 恢复「刷新」按钮
        redraw();
    }

    static std::vector<std::string> ListModsSafe(const std::string& vid) {
        std::vector<std::string> files;
        try { files = ListModsOf(vid); } catch (...) {}
        return files;
    }

    // 后台读取某实例的模组列表（详情页用），回来再重绘
    // 后台读取某实例的模组列表（详情页用），用 Fl::add_timeout 轮询，不要 Fl::awake
    struct ModLoadReq {
        PageLaunch* self = nullptr;
        long seq = 0;
        std::string vid;
        std::vector<std::string> files;
        std::atomic<bool> ready{false};
    };
    static void modLoadPoll(void* u) {
        auto* rr = (ModLoadReq*)u;
        if (!rr) return;
        if (!rr->ready.load(std::memory_order_acquire)) {
            Fl::repeat_timeout(0.05, modLoadPoll, rr);
            return;
        }
        if (rr->self && rr->seq == rr->self->loadSeq_.load()) {
            bool ok;
            {
                std::lock_guard<std::recursive_mutex> lk(rr->self->detailMtx_);
                ok = (rr->self->detailVid_ == rr->vid);
                if (ok) rr->self->modsCache_ = rr->files;
            }
            if (ok) rr->self->redraw();
        }
        delete rr;
    }
    void loadModsAsync(const std::string& vid) {
        if (vid.empty()) return;
        long mySeq = ++loadSeq_;
        auto* r = new ModLoadReq();
        r->self = this; r->seq = mySeq; r->vid = vid;
        std::thread([r]() {
            std::vector<std::string> files;
            try { files = ListModsOf(r->vid); } catch (...) {}
            r->files = std::move(files);
            r->ready.store(true, std::memory_order_release);
        }).detach();
        Fl::add_timeout(0.05, modLoadPoll, r);
    }

    // ---------- 布局 ----------
    int cardX() const { return x() + LP_SIDEBAR + 20; }
    int cardW() const { return w() - LP_SIDEBAR - 40; }
    int cardY(int i) const { return y() + 56 + i * (CARD_H + CARD_GAP) - cardScroll; }

    // 计算某张卡片的「设置」按钮矩形
    void settingsBtnRect(int i, int& bx, int& by, int& bw, int& bh) const {
        bw = 84; bh = 34;
        int ry = cardY(i);
        bx = cardX() + cardW() - bw - 16;
        by = ry + (CARD_H - bh) / 2;
    }

    static bool inRect(int rx, int ry, int rw, int rh, int mx, int my) {
        return mx >= rx && mx < rx + rw && my >= ry && my < ry + rh;
    }

    // ---------- 绘制 ----------
    // 内容高度：内容超出窗口时启用滚动（PageLaunch）
    int contentHeight() override { return h(); }   // 内容固定，不滚

    void draw() override {
        fill_round_rect(x(), y(), w(), h(), 0, clr_bg());
        drawScrollBegin();

        // 左侧导航栏
        fill_round_rect(x(), y(), LP_SIDEBAR, h(), 0, clr_sidebar());
        draw_text(x() + 20, y() + 14, LP_SIDEBAR - 40, 30, "启动", clr_dim(), 12);

        int iy = y() + 50;
        for (int i = 0; i < 2; ++i) {
            int ix = x() + 12, iw = LP_SIDEBAR - 24, ih = 38;
            bool sel = (subTab == i);
            bool hot = inRect(ix, iy, iw, ih, Fl::event_x(), Fl::event_y());

            // 选中：蓝底 + 白字 + 左侧亮条（一眼可辨）
            // 悬停：浅灰底；普通：深灰底
            if (sel) {
                fill_round_rect(ix, iy, iw, ih, 8, clr_accent2());
                fill_round_rect(ix, iy + 8, 4, ih - 16, 0, FL_WHITE);
            } else if (hot) {
                fill_round_rect(ix, iy, iw, ih, 8, clr_card_sel());
            } else {
                fill_round_rect(ix, iy, iw, ih, 8, clr_card());
            }

            draw_text(ix + 16, iy, iw - 28, ih, i == 0 ? "启动游戏" : "实例",
                      sel ? FL_WHITE : clr_dim(), sel ? 16 : 15);
            iy += 46;
        }

        if (subTab == 0) drawLaunchTab();
        else              drawInstanceTab();

        PageBase::draw();
        drawScrollEnd();
        drawFadeOverlay();   // 切换淡入
    }

    void drawLaunchTab() {
        int cx = x() + LP_SIDEBAR + 40;
        int cw = w() - LP_SIDEBAR - 80;
        if (cw < 120) cw = 120;

        draw_text(cx, y() + 20, cw, 26, "启动设置", clr_dim(), 12);

        std::string acct;
        if (g_cfg.authType == "microsoft")        acct = "账号: " + g_cfg.authName + "（微软）";
        else if (g_cfg.authType == "thirdparty")  acct = "账号: " + g_cfg.authName + "（第三方）";
        else                                      acct = "账号: " + g_cfg.playerName + "（离线）";

        draw_text(cx, y() + 56,  cw, 26, acct, clr_dim(), 15);
        draw_text(cx, y() + 82,  cw, 26, "内存: " + std::to_string(g_cfg.maxMemMB) + " MB", clr_dim(), 15);

        std::string ver = curVersionId().empty() ? "（未选择）" : curVersionId();
        draw_text(cx, y() + 108, cw, 26, "版本: " + ver, clr_dim(), 15);

        if (!g_cfg.javaPath.empty()) {
            std::string jv = JavaVersionOf(fs::u8path(g_cfg.javaPath));
            draw_text(cx, y() + 134, cw, 22,
                      std::string("Java: ") + (jv.empty() ? std::string("未知版本") : jv),
                      jv.empty() ? clr_err() : clr_ok(), 12);
        }

        // 右下角启动按钮
        int bw = 220, bh = 64;
        int bx = x() + w() - 24 - bw;
        int by = y() + h() - 24 - bh;

        int pst = g_progState.load();
        if (pst != 0) {
            int total = g_progTotal.load(), cur = g_progCur.load();
            float p = (pst == 1 && total > 0) ? ((float)cur / (float)total) : 1.0f;
            if (p > 1.0f) p = 1.0f;
            if (p < 0.0f) p = 0.0f;
            std::string s2 = (pst == 1)
                ? ("正在补全文件  " + std::to_string(cur) + " / " + std::to_string(total))
                : "正在启动游戏…";
            draw_text(bx - 20, by - 96, bw + 20, 24, s2, clr_dim(), 12);
            int barY = by - 64;
            fill_round_rect(bx - 20, barY, bw + 20, 16, 8, clr_card());
            int fw = (int)((bw + 20) * p);
            if (fw > 4) fill_round_rect(bx - 20, barY, fw, 16, 8, clr_accent2());
        }

        bool hot = inRect(bx, by, bw, bh, Fl::event_x(), Fl::event_y());
        fill_round_rect(bx, by, bw, bh, 10,
                        g_launching ? clr_card() : (hot ? clr_accent() : clr_accent2()));
        draw_text_center(bx, by, bw, bh, g_launching ? "启动中…" : "启动游戏",
                         g_launching ? clr_dim() : FL_WHITE, 18);

        if (!g_status.empty())
            draw_text(cx, y() + 166, cw, 80, g_status, clr_dim(), 12);
    }

    void drawInstanceTab() {
        int cx = cardX();
        int cw = cardW();
        if (cw < 120) cw = 120;

        std::vector<std::string> vers;
        { std::lock_guard<std::mutex> lk(g_versionsMtx); vers = g_versions; }

        if (!detailVid_.empty()) {
            drawDetail(cx, cw);
            return;
        }

        // ---------- 卡片列表 ----------
        draw_text(cx, y() + 18, 240, 30,
                  "实例 (" + std::to_string(vers.size()) + ")", clr_text(), 15);

        if (vers.empty()) {
            draw_text(cx, y() + 90, cw, 60,
                      "没有找到实例，请检查游戏目录设置", clr_err(), 13);
            return;
        }

        fl_push_clip(cx, y() + 52, cw, h() - 60);
        for (int i = 0; i < (int)vers.size(); ++i) {
            int ry = cardY(i);
            if (ry + CARD_H < y() + 52 || ry > y() + h()) continue;
            bool cur = (i == g_selVersion);

            fill_round_rect(cx, ry + 4, cw, CARD_H - 10, 10,
                            cur ? clr_card_sel() : clr_card());
            if (cur) fill_round_rect(cx + 3, ry + 14, 3, CARD_H - 30, 0, clr_accent2());

            std::string n = vers[i];
            draw_text(cx + 20, ry + 12, cw - 160, 30, n, clr_text(), 17);

            std::string tag = "原版";
            if (n.find("Fabric") != std::string::npos) tag = "Fabric";
            else if (n.find("Quilt") != std::string::npos) tag = "Quilt";
            else if (n.find("NeoForge") != std::string::npos) tag = "NeoForge";
            else if (n.find("Forge") != std::string::npos) tag = "Forge";
            draw_text(cx + 20, ry + 42, cw - 160, 20, tag, clr_dim(), 12);

            // 惰性统计：未统计(-1)时显示「…」，鼠标悬停或滚动到才真正读目录
            int nm = 0;
            bool known = false;
            { std::lock_guard<std::recursive_mutex> lk(detailMtx_);
              known = (i < (int)modCounts_.size() && modCounts_[i] >= 0);
              if (known) nm = modCounts_[i]; }
            draw_text(cx + 20, ry + 62, cw - 160, 20,
                      known ? (std::to_string(nm) + " 个模组") : std::string("检测中…"), clr_dim(), 11);
            // 设置按钮
            int bx, by, bw, bh;
            settingsBtnRect(i, bx, by, bw, bh);
            bool hot = inRect(bx, by, bw, bh, Fl::event_x(), Fl::event_y());
            fill_round_rect(bx, by, bw, bh, 7, hot ? clr_accent() : clr_accent2());
            draw_text_center(bx, by, bw, bh, "设置", FL_WHITE, 14);
        }
        fl_pop_clip();

        // ★ 实例卡片滚动条（卡片多时给用户可见提示）
        {
            int contentH = 0; { std::lock_guard<std::mutex> lk(g_versionsMtx); contentH = (int)g_versions.size() * (CARD_H + CARD_GAP); }
            int vis = h() - 60;
            if (contentH > vis && vis > 20) {
                int barH = vis * vis / contentH;
                if (barH < 30) barH = 30;
                int maxS = contentH - vis;
                int barY = y() + 56 + (vis - barH) * cardScroll / (maxS > 0 ? maxS : 1);
                fill_round_rect(x() + w() - 10, barY, 6, barH, 3, clr_card_sel());
            }
        }

        if (!g_status.empty())
            draw_text(cx, y() + h() - 30, cw, 24, g_status, clr_dim(), 12);
    }

    void drawDetail(int cx, int cw) {
        // 详情页按「版本ID」定位，不再依赖下标，避免后台刷新把下标刷新掉。
        std::string vid;
        std::vector<std::string> mods;
        {
            std::lock_guard<std::recursive_mutex> lk(detailMtx_);
            vid = detailVid_;
            mods = modsCache_;
        }
        if (vid.empty()) return;

        // 标题
        draw_text(cx, y() + 14, cw - 110, 34, vid, clr_text(), 20);

        // 返回按钮
        int bbx = cx + cw - 90, bby = y() + 16, bbw = 90, bbh = 30;
        bool hotBack = inRect(bbx, bby, bbw, bbh, Fl::event_x(), Fl::event_y());
        fill_round_rect(bbx, bby, bbw, bbh, 7, hotBack ? clr_card_sel() : clr_card());
        draw_text_center(bbx, bby, bbw, bbh, "返回", clr_text(), 14);

        // 模组数
        draw_text(cx, y() + 56, cw, 22,
                  "模组 (" + std::to_string(mods.size()) + ")", clr_dim(), 12);

        if (mods.empty()) {
            draw_text(cx, y() + 92, cw, 70,
                      "这个实例没有安装模组\n把 .jar 放进该实例的 mods 文件夹后会显示在这里",
                      clr_dim(), 12);
        } else {
            int my2 = y() + 84;
            const int rowH = 36;
            int maxRows = (h() - 160) / rowH;
            if (maxRows < 1) maxRows = 1;

            for (int i = 0; i < (int)mods.size() && i < maxRows; ++i) {
                const std::string& f = mods[i];
                bool dis = (f.size() > 13 && f.substr(f.size() - 13) == ".jar.disabled");

                fill_round_rect(cx, my2, cw, rowH - 4, 6, clr_card());

                fl_color(dis ? clr_dim() : clr_ok());
                fl_pie(cx + 8, my2 + rowH / 2 - 4, 8, 8, 0, 360);

                draw_text(cx + 26, my2, cw - 240, rowH - 4, f,
                          dis ? clr_dim() : clr_text(), 12);

                int tb = cx + cw - 190, tw = 88;
                bool hotT = inRect(tb, my2 + 3, tw, rowH - 10, Fl::event_x(), Fl::event_y());
                fill_round_rect(tb, my2 + 3, tw, rowH - 10, 5,
                                hotT ? clr_accent() : clr_accent2());
                draw_text_center(tb, my2 + 3, tw, rowH - 10,
                                 dis ? "启用" : "禁用", FL_WHITE, 11);

                int db = cx + cw - 96, dw = 88;
                bool hotD = inRect(db, my2 + 3, dw, rowH - 10, Fl::event_x(), Fl::event_y());
                fill_round_rect(db, my2 + 3, dw, rowH - 10, 5,
                                hotD ? clr_card() : clr_card_sel());
                draw_text_center(db, my2 + 3, dw, rowH - 10, "删除", clr_err(), 11);

                my2 += rowH;
            }
        }

        // 元信息
        int my = y() + h() - 90;
        std::string acct;
        if (g_cfg.authType == "microsoft")        acct = g_cfg.authName + "（微软）";
        else if (g_cfg.authType == "thirdparty")  acct = g_cfg.authName + "（外置）";
        else                                      acct = g_cfg.playerName + "（离线）";

        draw_text(cx, my, 80, 24, "账号", clr_dim(), 12);
        draw_text(cx + 80, my, cw - 80, 24, acct, clr_text(), 12);
        draw_text(cx, my + 26, 80, 24, "mods", clr_dim(), 12);
        std::string mdir;
        try { mdir = WToU8(ModsDirOf(vid).wstring()); } catch (...) { mdir = "(无法读取)"; }
        draw_text(cx + 80, my + 26, cw - 80, 24, mdir, clr_dim(), 11);

        if (!g_status.empty())
            draw_text(cx, y() + h() - 32, cw - 200, 24, g_status, clr_dim(), 12);
    }

    // ---------- 事件 ----------
    int handle(int e) override {
        // ===== 通用滚动：滚动条拖动 + 滚轮 =====
        if (handlePageBar(e, Fl::event_x(), Fl::event_y())) return 1;
        if (handlePageWheel(e, Fl::event_dy())) return 1;
        // ★ 先给子控件（btnRefresh 等）机会，否则它们永远收不到点击
        if (e == FL_PUSH || e == FL_RELEASE || e == FL_DRAG ||
            e == FL_MOVE || e == FL_ENTER || e == FL_LEAVE) {
            if (PageBase::handle(e)) return 1;
        }
        int mx = Fl::event_x(), my = Fl::event_y();

        if (e == FL_PUSH && Fl::event_button() == FL_LEFT_MOUSE) {
            // 左侧导航
            if (mx >= x() && mx < x() + LP_SIDEBAR) {
                int iy = y() + 50;
                for (int i = 0; i < 2; ++i) {
                    if (my >= iy && my < iy + 38) { setTab(i); return 1; }
                    iy += 46;
                }
                return 1;
            }

            if (subTab == 0) {
                // 启动按钮
                int bw = 220, bh = 64;
                int bx = x() + w() - 24 - bw;
                int by = y() + h() - 24 - bh;
                if (inRect(bx, by, bw, bh, mx, my)) { launchSelected(); return 1; }
                return 1;
            }

            // ---------- 实例页 ----------
            // ---------- 实例页 ----------
            int cx = cardX(), cw = cardW();

            // 详情页：返回 / 模组操作
            if (!detailVid_.empty()) {
                if (inRect(cx + cw - 90, y() + 16, 90, 30, mx, my)) {
                    closeDetail();
                    return 1;
                }
                int rowH = 36;
                int maxRows = (h() - 160) / rowH;
                if (maxRows < 1) maxRows = 1;
                std::string vid;
                std::vector<std::string> mods;
                {
                    std::lock_guard<std::recursive_mutex> lk(detailMtx_);
                    vid = detailVid_;
                    mods = modsCache_;
                }
                if (vid.empty()) { closeDetail(); return 1; }
                for (int i = 0; i < (int)mods.size() && i < maxRows; ++i) {
                    int ry = y() + 84 + i * rowH;
                    int tb = cx + cw - 190, tw = 88;
                    int db = cx + cw - 96,  dw = 88;
                    if (inRect(tb, ry + 3, tw, rowH - 10, mx, my)) {
                        std::string fn = mods[i];
                        std::string err;
                        ToggleModIn(vid, fn, err);
                        SetStatus(err.empty() ? (L"已切换：" + U8ToW(fn))
                                               : (L"失败：" + U8ToW(err)));
                        loadModsAsync(vid);
                        redraw();
                        return 1;
                    }
                    if (inRect(db, ry + 3, dw, rowH - 10, mx, my)) {
                        std::string fn = mods[i];
                        std::string err;
                        if (DeleteModIn(vid, fn, err)) SetStatus(L"已删除：" + U8ToW(fn));
                        else                           SetStatus(L"删除失败：" + U8ToW(err));
                        loadModsAsync(vid);
                        redraw();
                        return 1;
                    }
                }
                return 1;
            }

            // 卡片点击：先判「设置」按钮，再判整卡
            if (my >= y() + 52) {
                std::vector<std::string> verSnap;
                { std::lock_guard<std::mutex> lk(g_versionsMtx); verSnap = g_versions; }
                for (int i = 0; i < (int)verSnap.size(); ++i) {
                    int ry = cardY(i);
                    if (ry + CARD_H < y() + 52 || ry > y() + h()) continue;
                    if (my < ry || my >= ry + CARD_H) continue;

                    int bx, by, bw, bh;
                    settingsBtnRect(i, bx, by, bw, bh);
                    if (inRect(bx, by, bw, bh, mx, my)) {
                        g_selVersion = i;
                        showDetail(verSnap[i]);
                        SetStatus(L"打开设置：" + U8ToW(verSnap[i]));
                        return 1;
                    }
                    if (mx >= cx && mx < cx + cw) {
                        g_selVersion = i;
                        SetStatus(L"已选择实例：" + U8ToW(verSnap[i]));
                        redraw();
                        return 1;
                    }
                }
            }
            return 1;
        }

        if (e == FL_MOUSEWHEEL && subTab == 1 && detailVid_.empty()) {
            int maxS = 0; { std::lock_guard<std::mutex> lk(g_versionsMtx); maxS = (int)g_versions.size() * (CARD_H + CARD_GAP) - (h() - 60); }
            if (maxS < 0) maxS = 0;
            cardScroll += Fl::event_dy() * 40;
            if (cardScroll < 0) cardScroll = 0;
            if (cardScroll > maxS) cardScroll = maxS;
            redraw();
            return 1;
        }

        if (e == FL_ENTER || e == FL_LEAVE || e == FL_MOVE) { redraw(); return 1; }
        return PageBase::handle(e);
    }
};

// ---------------- 后台拉取加载器版本（带磁盘缓存）----------------
// 策略：缓存优先 + 后台刷新
//   ① 启动器启动时就把上次的版本清单读进内存（磁盘缓存 24 小时内有效）
//   ② 切换加载器时：有缓存 → 立刻显示（0ms），同时后台静默刷新
//                   无缓存 → 显示「正在获取…」，后台拉取
//   ③ 网络请求走并行竞速：多个源同时发，谁先回用谁（最快 1~2 秒）
static fs::path LoaderCachePath() {
    if (g_dataDir.empty()) return fs::path();
    return fs::u8path(g_dataDir) / L"loader_cache.json";
}

// 缓存结构：{ "fabric|26.3": {"ts": 1751..., "vers": ["0.16.0", ...]}, ... }
static std::mutex g_ldrCacheMutex;
static json       g_ldrCache;          // 内存里的缓存
static bool       g_ldrCacheLoaded = false;

static void LoaderCacheInit() {
    std::lock_guard<std::mutex> lk(g_ldrCacheMutex);
    if (g_ldrCacheLoaded) return;
    g_ldrCacheLoaded = true;
    fs::path p = LoaderCachePath();
    if (p.empty() || !FileExists(p)) return;
    try {
        std::ifstream f(p, std::ios::binary);
        std::string s((std::istreambuf_iterator<char>(f)), std::istreambuf_iterator<char>());
        json j = json::parse(s, nullptr, false);
        if (j.is_object()) g_ldrCache = j;
    } catch (...) {}
}

// 读缓存：返回 true 表示命中（且未过期）
static bool LoaderCacheGet(int kind, const std::string& mc, std::vector<std::string>& out, bool& stale) {
    LoaderCacheInit();
    std::lock_guard<std::mutex> lk(g_ldrCacheMutex);
    std::string key = std::to_string(kind) + "|" + mc;
    stale = true;
    if (!g_ldrCache.contains(key)) return false;
    const json& e = g_ldrCache[key];
    if (!e.is_object() || !e.contains("vers") || !e["vers"].is_array()) return false;

    out.clear();
    for (auto& v : e["vers"]) if (v.is_string()) out.push_back(v.get<std::string>());
    if (out.empty()) return false;

    long long ts = e.value("ts", 0LL);
    long long now = (long long)std::time(nullptr);
    stale = (now - ts > 86400);   // 超过 24 小时算过期（仍然先用着，再后台刷新）
    return true;
}

static void LoaderCachePut(int kind, const std::string& mc, const std::vector<std::string>& vers) {
    if (vers.empty()) return;
    LoaderCacheInit();
    json entry;
    entry["ts"] = (long long)std::time(nullptr);
    entry["vers"] = vers;

    std::lock_guard<std::mutex> lk(g_ldrCacheMutex);
    g_ldrCache[std::to_string(kind) + "|" + mc] = entry;

    // 写盘（限制条目数，最多 60 个）
    if (g_ldrCache.size() > 60) {
        // 简单清理：删掉最旧的
        std::string oldestKey;
        long long oldestTs = LLONG_MAX;
        for (auto& [k, v] : g_ldrCache.items()) {
            if (!v.is_object()) continue;
            long long ts = v.value("ts", 0LL);
            if (ts < oldestTs) { oldestTs = ts; oldestKey = k; }
        }
        if (!oldestKey.empty()) g_ldrCache.erase(oldestKey);
    }

    fs::path p = LoaderCachePath();
    if (p.empty()) return;
    try {
        fs::create_directories(p.parent_path());
        std::ofstream f(p, std::ios::binary | std::ios::trunc);
        f << g_ldrCache.dump();
    } catch (...) {}
}

// 并行竞速：多个 URL 同时发，第一个成功的胜出（不等其他人）
static std::string HttpRace(const std::vector<std::string>& urls, std::string& err, int timeoutMs = 15000) {
    if (urls.empty()) return std::string();
    if (urls.size() == 1) return HttpGetString(urls[0], err);

    struct Slot {
        std::string body, err;
        std::atomic<int>  done{ 0 };        // 1=成功 2=失败
        std::atomic<bool> cancel{ false };  // 竞速已结束，本槽位放弃
    };
    auto slots = std::make_shared<std::vector<std::shared_ptr<Slot>>>();
    for (size_t i = 0; i < urls.size(); ++i)
        slots->push_back(std::make_shared<Slot>());

    for (size_t i = 0; i < urls.size(); ++i) {
        auto s = (*slots)[i];
        std::string u = urls[i];
        std::thread([s, u]() {
            std::string e;
            std::string b = HttpGetString(u, e);
            s->body = std::move(b);
            s->err  = std::move(e);
            s->done = s->body.empty() ? 2 : 1;
        }).detach();
    }

    // 轮询：任何一个拿到有效内容就立刻返回
    // ★ 404 只说明「这个源没有」，不能当成最终结果；要等所有源都失败才算失败
    int elapsed = 0;
    std::string fallbackErr;
    while (elapsed < timeoutMs) {
        for (auto& s : *slots) {
            int d = s->done.load();
            if (d == 0) continue;
            if (d == 1 && !s->body.empty()) {
                for (auto& o : *slots) o->cancel = true;
                return s->body;
            }
            // 失败：记录错误，优先保留非 404 的（信息更有价值）
            if (d == 2 || (d == 1 && s->body.empty())) {
                std::string e = s->err.empty() ? "空响应" : s->err;
                if (fallbackErr.empty() || (fallbackErr.find("404") != std::string::npos
                                            && e.find("404") == std::string::npos))
                    fallbackErr = e;
            }
        }
        bool allDone = true;
        for (auto& s : *slots) if (s->done.load() == 0) { allDone = false; break; }
        if (allDone) break;
        std::this_thread::sleep_for(std::chrono::milliseconds(20));
        elapsed += 20;
    }
    for (auto& o : *slots) o->cancel = true;   // 超时也取消，释放残留请求
    err = fallbackErr.empty() ? "网络超时" : fallbackErr;
    return std::string();
}

// ============================ 下载页 ============================
//  两栏布局：左侧「游戏版本 / 加载器 / 模组」导航，右侧内容区。
//  任务进行中时整页切换为「下载进度」视图。
class PageDownload : public PageBase {
public:
public:
    int filterType = 0;        // 0=正式版 1=快照版 2=远古版 3=所有
    bool filterDropOpen = false;   // 版本类型下拉是否展开
    bool srcDropOpen = false;      // 模组来源下拉是否展开
    int  syncTabCache = -1;   // 上次同步时的 dlTab/detailIdx（避免每帧 resize）
    int  syncDetailCache = -2;
    int selIdx = -1;           // 列表里选中的行（g_dlView 下标）
    int detailIdx = -1;        // >=0 表示在版本详情（g_dlView 下标）
    int scroll = 0;
    std::string filter;        // 搜索词
    std::string detailErr;     // 详情加载错误

    // ---------- 重建指纹（只在真正变化时 rebuild）----------
    size_t      lastNVers_ = (size_t)-1;
    int         lastSrcGen_ = -2;
    int         lastFilterType_ = -1;
    std::string lastFilterStr_;

    // 详情缓存
    std::string dId, dType, dDate, dUrl;
    std::string dMcVer, dJavaVer, dLoader;
    long long dSizeAssets = 0;
    int dLibCount = 0, dFileCount = 0;
    bool detailLoaded = false;
    std::atomic<int>  detailGen{ 0 };      // 详情加载代号（防旧结果覆盖）
    std::mutex        detailMtx;           // 保护详情字段
    int loaderSel = 0;   // ★ 主加载器：0=原版 1=Fabric 2=Quilt 3=Forge 4=NeoForge
    int addonSel = -1;   // ★ 配件（可叠加）：-1=无 0=QSL 1=Fabric API
    // ==== 加载器/配件/版本下拉：绘制与点击共用同一套坐标 ====
    static const int LBW = 100, LBH = 30, LGAP = 6;   // 主加载器按钮
    static const int ABW = 100, AGAP = 6;             // 配件按钮
    int ldrX() const { return x() + 20; }
    int ldrRow1Y() const { return y() + h() - 232; }        // 第一行
    int ldrRow2Y() const { return ldrRow1Y() + LBH + 8; }   // 第二行
    int ldrMainX(int i) const  { return ldrX() + i * (LBW + LGAP); }
    int ldrAddonX(int i) const { return ldrX() + i * (ABW + AGAP); }
    // ★ 第二行右侧：加载器版本下拉 + 配件版本下拉 并排，各自独立
    static const int VW = 170;
    int ldrVerX() const  { return x() + w() - 40 - VW; }                   // 配件版本下拉（最右）
    int addonVerX() const { return ldrVerX(); }
    int ldrVerX2() const { return ldrVerX() - VW - 8; }                    // 加载器版本下拉（左一个）
    // 输入框放到第三行，避免和版本下拉抢位置
    int ldrNameX() const { return ldrX(); }
    int ldrNameY() const { return ldrRow2Y() + LBH + 6; }
    int ldrNameW() const { return 300; }
    int ldrVerW() const { return VW; }
    bool loaderDropOpen = false;             // 加载器下拉是否展开
    static const char* kLoaderNames[7];   // 原版/Fabric/Quilt/Forge/NeoForge/QSL/FabricAPI

    // ---------- 加载器版本自选 ----------
    std::vector<std::string> ldrVers;        // 该加载器的可用版本
    int  ldrSel = -1;                        // 选中的版本下标（-1=自动最新）
    bool ldrVerOpen = false;                 // 版本下拉是否展开
    int  ldrVerScroll = 0;
    bool ldrVersLoaded = false;              // 是否已拉取过
    int  ldrVersFor = -1;                    // 已拉取的加载器种类
    std::string ldrVersMc;                   // 已拉取对应的 MC 版本
    std::string ldrVersErr;                  // 拉取失败原因

    // ---------- 配件版本自选（QSL / Fabric API，独立于主加载器）----------
    // ★ 选了配件之后，下拉框原来只显示主加载器的版本，配件版本根本选不了。
    //   这里给配件单独一套状态：addonVers[] 存该配件的版本，
    //   addonSel 变了就重新拉，下拉框在有配件时优先显示配件版本。
    std::vector<std::string> addonVers;
    int  addonVerSel = -1;
    bool addonVersLoaded = false;
    int  addonVersFor = -2;                  // 已拉取对应的配件下标（-2=未拉过）
    std::string addonVersMc;
    std::string addonVersErr;
    bool addonVerOpen = false;
    int  addonVerScroll = 0;

    RoundInput* search = nullptr;
    RoundInput* modSearch = nullptr;   // 模组页搜索框
    RoundButton* btnInstall = nullptr;
    RoundInput* edInstName = nullptr;   // 实例文件夹名称（详情页可改）
    std::string instName;               // 当前详情页输入的实例名

    static const int ITEM_H = 52;
    static const int ITEM_GAP = 5;
    static const int TYPE_W = 130;
    static const int TOOLBAR_Y = 18;
    static const int TAB_W = 72;
    // ==================== 标签页：0=版本 1=模组 ====================
    int dlTab = 0;

    // ---------- 模组页状态 ----------
    std::string modQuery;          // 搜索词
    int  modScroll = 0;
    int  modSel = -1;              // 选中的搜索结果
    int  modDetail = -1;           // >=0 进入模组详情
    std::string modDetailSlug, modDetailTitle, modDetailDesc;
    int  modVerSel = -1;           // 选中的模组版本
    int  modVerScroll = 0;
    std::string modErr;
    bool modAutoLoaded = false;    // 是否已自动拉过热门列表
    int  modCat = 0;    // 0=Mod 1=整合包 2=数据包 3=资源包 4=光影包


    PageDownload(int W, int H) : PageBase(W, H) {
        // 版本页的搜索框
        search = new RoundInput(0, 0, 220, 32);
        search->callback([](Fl_Widget* w, void* d) {
            auto* self = (PageDownload*)d;
            self->filter = safe_str(((Fl_Input*)w)->value());
            self->rebuild();
        }, this);
        addTo(this, search, W - 240, TOOLBAR_Y);

        // 模组页的搜索框（真控件，可输入）
        modSearch = new RoundInput(0, 0, 300, 32);
        modSearch->callback([](Fl_Widget* w, void* d) {
            auto* self = (PageDownload*)d;
            self->modQuery = safe_str(((Fl_Input*)w)->value());
        }, this);
        addTo(this, modSearch, CAT_W + 16, TOOLBAR_Y);   // 与 modSearchRect 一致


        // ★ 实例文件夹名称（下载前可改）
        edInstName = new RoundInput(0, 0, 300, 30);
        addTo(this, edInstName, -9999, -9999);
        edInstName->hidden_ = true;
        edInstName->hide();

        btnInstall = new RoundButton(0, 0, 150, 42, "下载并安装", true);
        btnInstall->callback([](Fl_Widget*, void* d) { ((PageDownload*)d)->install(); }, this);
        addTo(this, btnInstall, W - 170, H - 60);

        end();
        // ★ 构造完立刻应用一次可见性：避免两个搜索框同时显示（原实现要等第一次 draw 才同步）
        initSync();
        rebuild();
        syncIfChanged();
    }

    // 切换标签时显示/隐藏对应的搜索框
    // 状态没变就不重排（避免每帧调整控件位置）
    int lastSyncTab_ = -2, lastSyncDetail_ = -3, lastSyncMod_ = -4;
    bool syncInited_ = false;

    void initSync() {
        lastSyncTab_ = -2; lastSyncDetail_ = -3; lastSyncMod_ = -4;
        syncSearchVisible();
    }
    void syncIfChanged() {
        if (lastSyncTab_ == dlTab && lastSyncDetail_ == detailIdx && lastSyncMod_ == modDetail) return;
        lastSyncTab_ = dlTab;
        lastSyncDetail_ = detailIdx;
        lastSyncMod_ = modDetail;
        syncSearchVisible();
    }

    // lastSyncTab_ / lastSyncDetail_ / lastSyncMod_ 已在上面声明

    void syncSearchVisible() {
        if (!search || !modSearch || !btnInstall) return;
        // ★ 状态没变就跳过（原实现每帧 resize + redraw → 无限重绘循环，导致卡顿）
        if (lastSyncTab_ == dlTab && lastSyncDetail_ == detailIdx && lastSyncMod_ == modDetail)
            return;
        lastSyncTab_    = dlTab;
        lastSyncDetail_ = detailIdx;
        lastSyncMod_    = modDetail;

        bool verTab    = (dlTab == 0);
        bool verDetail = (verTab && detailIdx >= 0);
        bool verList   = (verTab && detailIdx < 0 && modDetail < 0);
        bool modList   = (!verTab && modDetail < 0);

        search->hidden_    = !verList;
        modSearch->hidden_ = !modList;
        btnInstall->hidden_ = !verDetail;

        if (verList) search->resize(x() + w() - 250, y() + TOOLBAR_Y, 230, 32);
        else         search->resize(-9999, -9999, 230, 32);

        if (modList) {
            int tBtnX, tBoxX, tSrcX, tBoxW;
            modToolbar(tBtnX, tBoxX, tSrcX, tBoxW);
            modSearch->resize(tBoxX, y() + TOOLBAR_Y, tBoxW, 32);
        } else {
            modSearch->resize(-9999, -9999, 240, 32);
        }

        if (verDetail) btnInstall->resize(x() + w() - 170, y() + h() - 60, 150, 42);
        else           btnInstall->resize(-9999, -9999, 150, 42);

        // ★ 实例名输入框：只在版本详情页显示（第二行，配件右侧、版本下拉左边）
        if (edInstName) {
            if (verDetail) {
                edInstName->hidden_ = false;
                edInstName->show();
                int bx = ldrNameX(), bw = ldrNameW();
                if (bw < 80) bw = 80;
                edInstName->resize(bx, ldrNameY(), bw, LBH);
            } else {
                edInstName->hidden_ = true;
                edInstName->hide();
                edInstName->resize(-9999, -9999, 200, LBH);
            }
        }
        // 不在这里 redraw()：本函数在 draw() 中被调用
    }

    void resize(int X, int Y, int W, int H) override {
        PageBase::resize(X, Y, W, H);
        syncSearchVisible();   // 拉伸时也按当前标签重新定位
    }


    // ---------- 数据 ----------
    void snapshot(std::vector<McVer>& out) {
        std::lock_guard<std::mutex> lk(g_mcVersMutex);
        out = g_mcVers;
    }

    void rebuild() {
        std::vector<McVer> all;
        snapshot(all);

        g_dlView.clear();
        for (int i = 0; i < (int)all.size(); ++i) {
            const McVer& v = all[i];
            bool rel  = (v.type == "release");
            bool snap = (v.type == "snapshot");
            bool old  = (v.type == "old_beta" || v.type == "old_alpha");
            bool pass = false;
            switch (filterType) {
                case 0: pass = rel;  break;
                case 1: pass = snap; break;
                case 2: pass = old;  break;
                case 3: pass = IsAprilFools(v); break;  // ★ 愚人节版本
                default: pass = true; break;
            }
            if (!pass) continue;
            if (!filter.empty() && v.id.find(filter) == std::string::npos) continue;
            g_dlView.push_back(i);
        }
        if (selIdx >= (int)g_dlView.size()) selIdx = -1;
        if (detailIdx >= (int)g_dlView.size()) detailIdx = -1;
        clampScroll();
        redraw();
    }

    int maxScroll() const {
        int contentH = (int)g_dlView.size() * (ITEM_H + ITEM_GAP);
        int vis = h() - ITEM_TOP() - 70;
        return contentH > vis ? contentH - vis : 0;
    }
    int ITEM_TOP() const { return 62; }

    void clampScroll() {
        int m = maxScroll();
        if (scroll < 0) scroll = 0;
        if (scroll > m) scroll = m;
    }

    void openDetail(int idx) {
        detailIdx = idx;
        selIdx = idx;
        detailLoaded = false;
        detailErr.clear();
        dId = dType = dDate = dUrl = dMcVer = dJavaVer = dLoader = "";
        dSizeAssets = 0; dLibCount = 0; dFileCount = 0;

        // ★ 换版本时清掉配件版本缓存（配件的可用版本是跟 MC 版本绑定的）
        addonVers.clear();
        addonVerSel = -1;
        addonVersLoaded = false;
        addonVersFor = -2;
        addonVersMc.clear();
        addonVersErr.clear();
        addonVerOpen = false;
        addonVerScroll = 0;
        ldrVerOpen = false;

        if (idx >= 0 && idx < (int)g_dlView.size()) {
            std::vector<McVer> all;
            snapshot(all);
            int gi = g_dlView[idx];
            if (gi >= 0 && gi < (int)all.size()) {
                dId = all[gi].id;

            // ★ 实例名默认 = 版本号（用户可改）
            instName = all[gi].id;
            if (edInstName) {
                edInstName->value(instName.c_str());
                edInstName->callback([](Fl_Widget* w, void* d) {
                    ((PageDownload*)d)->instName = safe_str(((Fl_Input*)w)->value());
                }, this);
            }
            lastSyncDetail_ = -3;   // 强制重新布局
                dType = all[gi].type;
                dDate = all[gi].date;
                dUrl = all[gi].url;
                // ★ 后台加载详情（里面有网络请求，绝不能放在 UI 线程）
                McVer v = all[gi];
                int gen = ++detailGen;
                std::thread([this, v, gen]() {
                    try { std::locale::classic(); } catch (...) {}
                    // 本地有 version.json 就直接读
                    fs::path local = GameDirPath() / L"versions"
                                   / fs::u8path(v.id) / fs::u8path(v.id + ".json");
                    std::string body;
                    std::string err;
                    if (FileExists(local)) {
                        std::ifstream f{ local, std::ios::binary };
                        if (f) { std::stringstream ss; ss << f.rdbuf(); body = ss.str(); }
                    } else {
                        std::vector<unsigned char> d;
                        std::string e;
                        if (HttpRequest(v.url, "GET", "", "", d, e) && !d.empty())
                            body.assign(d.begin(), d.end());
                        else
                            err = e.empty() ? "无法获取版本信息" : e;
                    }
                    std::lock_guard<std::mutex> lk(detailMtx);
                    if (gen != detailGen.load()) return;   // 又点了别的
                    if (!err.empty()) detailErr = err;
                    if (!body.empty()) parseDetailMeta(body);
                    detailLoaded = true;
                    if (g_hwnd) PostMessageW(g_hwnd, WM_APP_DONE, 0, 0);
                }).detach();
            }
        }
        redraw();
    }

    // 解析版本 JSON 元信息（在后台线程调用，需持有 detailMtx）
    void parseDetailMeta(const std::string& body) {
        dJavaVer.clear(); dLibCount = 0; dFileCount = 0; dSizeAssets = 0;
        json j = json::parse(body, nullptr, false);
        if (!j.is_object()) return;
        if (j.contains("javaVersion") && j["javaVersion"].is_object()) {
            if (j["javaVersion"].contains("majorVersion")) {
                try { dJavaVer = std::to_string(j["javaVersion"]["majorVersion"].get<int>()); } catch (...) {}
            }
        }
        if (j.contains("libraries") && j["libraries"].is_array())
            dLibCount = (int)j["libraries"].size();
        if (j.contains("downloads") && j["downloads"].is_object()
            && j["downloads"].contains("client")
            && j["downloads"]["client"].is_object()) {
            const json& cl = j["downloads"]["client"];
            if (cl.contains("size")) { try { dSizeAssets = cl["size"].get<long long>(); } catch (...) {} }
        }
        if (j.contains("assetIndex") && j["assetIndex"].is_object()
            && j["assetIndex"].contains("totalSize")) {
            try { dSizeAssets += j["assetIndex"]["totalSize"].get<long long>(); } catch (...) {}
        }
    }


    // ---------- 拉取加载器可用版本（后台线程，不阻塞 UI）----------
    // ★ 这些状态改为 static：后台线程不再依赖 this，页面析构也不会野指针
    static std::atomic<int>  ldrBusy[7];   // ★ 每个加载器独立（0..6）
    static std::mutex        ldrMutex;
    static std::vector<std::string> ldrResult;
    static std::string       ldrResultErr;
    static int               ldrResultKind;
    static std::atomic<int>  ldrResultReady;

    // ★ 统一入口：fromAddon=false 手主加载器版本，true 拉配件版本。
    //   kind 取值：主加载器 1..4；配件 5=QSL 6=Fabric API
    void loadLoaderVersions(bool fromAddon = false, int addonKind = -1) {
        if (!fromAddon) {
            if (loaderSel <= 0) return;   // 原版没有版本可选
            if (ldrVersLoaded && ldrVersFor == loaderSel && ldrVersMc == dId) return;
        } else {
            if (addonKind < 0) return;
            if (addonVersLoaded && addonVersFor == addonKind && addonVersMc == dId) return;
        }

        std::string mc = dId;
        int kind = fromAddon ? (addonKind == 0 ? 5 : 6) : loaderSel;

        // ★ ① 缓存优先：命中就立刻显示（0ms），后台再静默刷新
        std::vector<std::string> cached;
        bool stale = true;
        bool hit = LoaderCacheGet(kind, mc, cached, stale);

        if (hit) {
            if (!fromAddon) {
                ldrVers    = cached;
                ldrVersErr.clear();
                ldrSel     = 0;
                ldrVersLoaded = true;
                ldrVersFor = kind;
                ldrVersMc  = mc;
            } else {
                addonVers    = cached;
                addonVersErr.clear();
                addonVerSel  = 0;
                addonVersLoaded = true;
                addonVersFor = addonKind;
                addonVersMc  = mc;
            }
            redraw();
            if (!stale) return;   // 24h 内的缓存直接用，不打扰
            // 过期缓存：继续用，但后台悄悄更新（不显示「正在获取」）
        }

        if (kind < 0 || kind > 6) return;
        if (ldrBusy[kind].exchange(1) == 1) return;   // 同 kind 不重复拉

        if (!hit) {
            if (!fromAddon) {
                ldrVers.clear();
                ldrSel = -1;
                ldrVerScroll = 0;
                ldrVersErr = "正在获取加载器版本…";
                ldrVersLoaded = true;
                ldrVersFor = kind;
                ldrVersMc  = mc;
            } else {
                addonVers.clear();
                addonVerSel = -1;
                addonVerScroll = 0;
                addonVersErr = "正在获取配件版本…";
                addonVersLoaded = true;
                addonVersFor = addonKind;
                addonVersMc  = mc;
            }
            redraw();
        }

        // ★ ② 后台：并行竞速拉取
        std::thread([mc, kind, hit]() {
            if (g_appClosing.load()) { ldrBusy[kind] = 0; return; }
            try { std::locale::classic(); } catch (...) {}

            std::vector<std::string> urls;
            switch (kind) {
                case 1:
                    // ★ 官方源优先：镜像对刚发布的新版本常常 404/未同步
                    urls.push_back("https://meta.fabricmc.net/v2/versions/loader/" + mc);
                    urls.push_back("https://bmclapi2.bangbang93.com/fabric-meta/v2/versions/loader/" + mc);
                    break;
                case 2:
                    urls.push_back("https://meta.quiltmc.org/v3/versions/loader/" + mc);
                    urls.push_back("https://bmclapi2.bangbang93.com/quilt-meta/v3/versions/loader/" + mc);
                    break;
                case 3:
                    urls.push_back("https://files.minecraftforge.net/net/minecraftforge/forge/promotions_slim.json");
                    urls.push_back("https://bmclapi2.bangbang93.com/forge/minecraft/" + mc);
                    break;
                case 4:
                    urls.push_back("https://bmclapi2.bangbang93.com/neoforge/list/" + mc);
                    break;
                case 5:
                    urls.push_back("https://api.modrinth.com/v2/project/qsl/version?game_versions=[%22" + mc + "%22]&loaders=[%22quilt%22]");
                    break;
                case 6:
                    urls.push_back("https://api.modrinth.com/v2/project/fabric-api/version?game_versions=[%22" + mc + "%22]&loaders=[%22fabric%22]");
                    break;
                default: ldrBusy[kind] = 0; return;
            }

            Log("[加载器] kind=" + std::to_string(kind) + " mc=" + mc +
                " urls=" + std::to_string(urls.size()) + " 有缓存=" + (hit ? "是" : "否"));

            std::string err;
            std::string body = HttpRace(urls, err, 8000);

            std::vector<std::string> vers;
            std::string verr;

            if (body.empty()) {
                verr = err.empty() ? "无法获取版本列表" : err;
                Log("[加载器] 竞速失败: " + verr);
            } else {
                json j = json::parse(body, nullptr, false);
                if (!j.is_array())      verr = "版本列表格式异常";
                else if (j.empty())     verr = "没有适配此版本的加载器";
                else {
                    for (auto& x : j) {
                        std::string v;
                        if (kind == 5 || kind == 6) {
                            v = x.value("version_number", x.value("name", std::string()));
                        } else if (kind == 1 || kind == 2) {
                            if (x.contains("loader") && x["loader"].is_object())
                                v = x["loader"].value("version", std::string());
                        } else {
                            v = x.value("version", std::string());
                        }
                        if (!v.empty()) vers.push_back(v);
                    }
                    if (vers.empty()) verr = "没有适配此版本的加载器";
                }
                Log("[加载器] 解析到 " + std::to_string(vers.size()) + " 个版本");
            }

            // 有结果就写缓存
            if (!vers.empty()) LoaderCachePut(kind, mc, vers);

            {
                std::lock_guard<std::mutex> lk(ldrMutex);
                ldrResult     = std::move(vers);
                ldrResultErr  = verr;
                ldrResultKind = kind;
            }
            ldrResultReady = 1;
        }).detach();
    }

    // 由 draw() 每帧调用：有新结果就取过来
    void pollLoaderResult() {
        if (ldrResultReady.load() != 1) return;
        ldrResultReady = 0;
        std::vector<std::string> vers;
        std::string e;
        int kind = -1;
        {
            std::lock_guard<std::mutex> lk(ldrMutex);
            vers = ldrResult;
            e    = ldrResultErr;
            kind = ldrResultKind;
        }
        // ★ 只清对应 kind 的 busy（旧加载器结果不影响新的）
        if (kind >= 0 && kind < 7) ldrBusy[kind] = 0;
        // ★ kind 5/6 = 配件（QSL / Fabric API），写到 addonVers 而不是 ldrVers
        if (kind == 5 || kind == 6) {
            int ak = (kind == 5) ? 0 : 1;
            // 结果过期（用户已经切到别的配件/关掉配件）就丢掉
            if (addonSel == ak) {
                addonVers    = vers;
                addonVersErr = e;
                addonVersFor = ak;
                addonVersMc  = dId;
                if (!vers.empty()) addonVerSel = 0;
            }
        } else {
            ldrVers    = vers;
            ldrVersErr = e;
            if (!vers.empty()) ldrSel = 0;
        }
        redraw();
    }


    // 当前选中的加载器版本（空 = 让后端自动选最新）
    std::string selectedLoaderVersion() const {
        if (ldrSel >= 0 && ldrSel < (int)ldrVers.size()) return ldrVers[ldrSel];
        return "";
    }
    // 当前选中的配件版本（空 = 自动最新）
    std::string selectedAddonVersion() const {
        if (addonVerSel >= 0 && addonVerSel < (int)addonVers.size()) return addonVers[addonVerSel];
        return "";
    }

    void install() {
        int use = (detailIdx >= 0) ? detailIdx : selIdx;
        if (use < 0 || use >= (int)g_dlView.size()) {
            g_status = L"请先选择一个版本";
            redraw();
            return;
        }
        std::string mcId, mcUrl;
        {
            std::lock_guard<std::mutex> lk(g_mcVersMutex);
            int idx = g_dlView[use];
            if (idx < 0 || idx >= (int)g_mcVers.size()) return;
            mcId  = g_mcVers[idx].id;
            mcUrl = g_mcVers[idx].url;
        }

        // 加载器（0=原版 1=Fabric 2=Quilt 3=Forge 4=NeoForge 5=QSL 6=FabricAPI）
        // ★ 主加载器（0-4）+ 配件（-1=无 0=QSL 1=FabricAPI）
        const int loader = loaderSel;
        const int addon  = addonSel;
        const std::string lv = selectedLoaderVersion();
        // ★ 配件版本（QSL / Fabric API），空 = 自动最新
        const std::string av = selectedAddonVersion();
        // ★ 自定义实例名（用户可在详情页改文件夹名）
        std::string iname = instName;
        if (iname.empty()) iname = mcId;
        // ★ 净化：去掉 Windows 非法文件名字符和首尾空白，防止 fs::u8path 失败
        {
            std::string s2; s2.reserve(iname.size());
            for (char ch : iname) {
                if (ch == '\\' || ch == '/' || ch == ':' || ch == '*' || ch == '?'
                    || ch == '"' || ch == '<' || ch == '>' || ch == '|') continue;
                if ((unsigned char)ch < 0x20) continue;
                s2.push_back(ch);
            }
            while (!s2.empty() && (s2.back() == ' ' || s2.back() == '.')) s2.pop_back();
            size_t b = 0; while (b < s2.size() && s2[b] == ' ') ++b;
            s2 = s2.substr(b);
            if (s2.empty() || s2 == "." || s2 == "..") s2 = mcId;
            if (s2.size() > 64) {
                size_t cut = 64;
                while (cut > 0 && ((unsigned char)s2[cut] & 0xC0) == 0x80) --cut;
                s2 = s2.substr(0, cut);
            }
            iname = s2;
        }

        // ★ 配件需要专门的加载器实体时，用带后缀的独立实例名
        std::string addonInst = iname;
        if (addon == 0 && loader != 2) addonInst = iname + "-Quilt";
        else if (addon == 1 && loader != 1) addonInst = iname + "-Fabric";
        std::string label = mcId;
        if (loader > 0) label += " + " + std::string(kLoaderNames[loader]);
        if (addon == 0)  label += " + QSL";
        if (addon == 1)  label += " + Fabric API";

        g_progCur = 0; g_progTotal = 0; g_dlBytes = 0;
        g_dlTarget = U8ToW(label);
        g_launching = true;
        g_dlCancel = false;
        g_dlViewHidden = false;
        g_taskPaused = false;
        g_taskBytesPerSec = 0;

        std::thread([mcId, mcUrl, loader, addon, lv, av, iname, addonInst]() {
            // ---- ① 主加载器 ----
            switch (loader) {
            case 0: InstallVersionThread(mcId, mcUrl, iname); break;
            case 1: InstallMetaLoaderThread(mcId, false, lv); break;
            case 2: InstallMetaLoaderThread(mcId, true,  lv); break;
            case 3: InstallInstallerThread(mcId, false, lv);  break;
            case 4: InstallInstallerThread(mcId, true,  lv);  break;
            }
            // ---- ② 配件（可叠加，装到对应实例）----
            if (addon == 0) {
                // QSL → 需要 Quilt 实例
                if (loader != 2) {
                    bool hasQuilt = false;
                    {
                        std::lock_guard<std::mutex> lk(g_mcVersMutex);
                        for (auto& v : g_versions)
                            if (v.find(mcId) == 0 && v.find("Quilt") != std::string::npos
                                && v.find("API") == std::string::npos) { hasQuilt = true; break; }
                    }
                    if (!hasQuilt) {
                        SetStatus(L"正在安装 Quilt（QSL 前置）…");
                        InstallMetaLoaderThread(mcId, true, "");
                        g_needScanVersions = true;
                    }
                }
                InstallModrinthModThread("qsl", mcId, "quilt", addonInst, av);
            } else if (addon == 1) {
                // Fabric API → 需要 Fabric 实例
                if (loader != 1) {
                    bool hasFabric = false;
                    {
                        std::lock_guard<std::mutex> lk(g_mcVersMutex);
                        for (auto& v : g_versions)
                            if (v.find(mcId) == 0 && v.find("Fabric") != std::string::npos
                                && v.find("API") == std::string::npos) { hasFabric = true; break; }
                    }
                    if (!hasFabric) {
                        SetStatus(L"正在安装 Fabric（Fabric API 前置）…");
                        InstallMetaLoaderThread(mcId, false, "");
                        g_needScanVersions = true;
                    }
                }
                InstallModrinthModThread("fabric-api", mcId, "fabric", addonInst, av);
            }
            TaskRefreshCounters();
            g_taskActive = false;
            g_launching = false;
            g_dlViewHidden = false;
            g_taskPaused = false;
            g_taskBytesPerSec = 0;
            Fl::awake();
        }).detach();
    }

    // 只在「源数据或筛选条件」真的变化时重建列表
    // UI 线程安全读取模组列表（拷贝一份，避免后台 resize 导致悬垂引用）
    std::vector<ModHit> snapshotModHits() {
        std::lock_guard<std::mutex> lk(g_modHitsMutex);
        return g_modHits;
    }

    bool maybeRebuild() {
        size_t nVers = 0;
        { std::lock_guard<std::mutex> lk(g_mcVersMutex); nVers = g_mcVers.size(); }
        int srcGen = g_mcVersState.load();
        bool changed = (nVers != lastNVers_) ||
                       (srcGen != lastSrcGen_) ||
                       (filterType != lastFilterType_) ||
                       (filter != lastFilterStr_);
        if (changed) {
            lastNVers_      = nVers;
            lastSrcGen_     = srcGen;
            lastFilterType_ = filterType;
            lastFilterStr_  = filter;
            rebuild();
        }
        return changed;
    }

    void refresh() override {
        // ★ 版本清单：优先用本地缓存，立刻有内容；后台再更新
        int st = g_mcVersState.load();
        if (g_mcVers.empty() && st != 1) {
            // ① 先尝试磁盘缓存；没有就用内置清单（都是瞬间，不联网）
            std::vector<McVer> cached;
            if (LoadManifestCache(cached) && !cached.empty()) {
                { std::lock_guard<std::mutex> lk(g_mcVersMutex); g_mcVers = std::move(cached); }
            } else {
                std::vector<McVer> builtin;
                SeedBuiltinVersions(builtin);
                { std::lock_guard<std::mutex> lk(g_mcVersMutex); g_mcVers = std::move(builtin); }
            }
            // ② 后台刷新（不阻塞 UI）
            g_mcVersState = (g_mcVers.empty() ? 1 : 2);
            std::thread([]() {
                try { std::locale::classic(); } catch (...) {}
                FetchManifestThread();
            }).detach();
        }

        // ★ 统一走 maybeRebuild（指纹判断，不重复重建）
        maybeRebuild();
        redraw();
    }

    // ---------- 布局辅助 ----------
    int listX() const { return x() + 20; }
    int listW() const { return w() - 40; }

    // 版本列表滚动条矩形（绘制与拖动共用，保证坐标一致）
    bool listBarRect(int& bx, int& by, int& bw, int& bh) {
        int maxS = maxScroll();
        if (maxS <= 0) return false;
        int vis = h() - ITEM_TOP() - 70;
        int contentH = (int)g_dlView.size() * (ITEM_H + ITEM_GAP);
        if (contentH <= 0) return false;
        bh = vis * vis / contentH;
        if (bh < 30) bh = 30;
        bw = 6;
        bx = x() + w() - 12;
        int top = y() + ITEM_TOP();
        by = top + (vis - bh) * scroll / maxS;
        return true;
    }

    bool draggingListBar = false;

    // 拖动版本列表滚动条；返回 true 表示事件已消费
    bool handleListBar(int e, int mx2, int my2) {
        int bx, by, bw, bh;
        int maxS = maxScroll();
        if (maxS <= 0) { draggingListBar = false; return false; }
        if (!listBarRect(bx, by, bw, bh)) return false;

        if (e == FL_PUSH && Fl::event_button() == FL_LEFT_MOUSE) {
            // 横向放宽到 14px，方便点中
            if (mx2 >= bx - 8 && mx2 <= bx + bw + 6 && my2 >= by - 4 && my2 <= by + bh + 4) {
                draggingListBar = true;
                // 点在滑块外：先跳过去
                if (my2 < by || my2 > by + bh) {
                    int vis = h() - ITEM_TOP() - 70;
                    int avail = vis - bh;
                    if (avail > 0) {
                        int rel = my2 - y() - ITEM_TOP() - bh / 2;
                        scroll = rel * maxS / avail;
                        clampScroll();
                        redraw();
                    }
                }
                return true;
            }
            return false;
        }
        if (draggingListBar && (e == FL_DRAG || e == FL_MOVE)) {
            int vis = h() - ITEM_TOP() - 70;
            int avail = vis - bh;
            if (avail > 0) {
                int rel = my2 - y() - ITEM_TOP() - bh / 2;
                scroll = rel * maxS / avail;
                clampScroll();
                redraw();
            }
            return true;
        }
        if (draggingListBar && e == FL_RELEASE) {
            draggingListBar = false;
            redraw();
            return true;
        }
        return false;
    }

    int itemY(int i) const {
        return y() + ITEM_TOP() + i * (ITEM_H + ITEM_GAP) - scroll;
    }

    static bool inRect(int rx, int ry, int rw, int rh, int mx, int my) {
        return mx >= rx && mx < rx + rw && my >= ry && my < ry + rh;
    }

    void toolbarRect(int which, int& bx, int& by, int& bw, int& bh) const {
        if (which == 0) {
            // 版本类型下拉：标签右侧，搜索框左边
            bx = x() + 20 + 2 * (TAB_W + 6) + 8;
            by = y() + TOOLBAR_Y;
            bw = 130; bh = 32;
        } else {
            // 返回按钮：右上角
            bx = x() + w() - 110;
            by = y() + TOOLBAR_Y;
            bw = 90; bh = 32;
        }
    }

    // 刷新按钮：版本类型下拉右侧
    void refreshBtnRect(int& bx, int& by, int& bw, int& bh) const {
        int dx, dy, dw, dh;
        toolbarRect(0, dx, dy, dw, dh);
        bx = dx + dw + 8; by = dy; bw = 34; bh = 32;
    }

    // ---------- 绘制 ----------
    // 标签页矩形：0=版本 1=模组
    void dlTabRect(int which, int& tx, int& ty, int& tw, int& th) const {
        tw = 72; th = 30;
        tx = x() + 20 + which * (tw + 6);
        ty = y() + TOOLBAR_Y + 1;
    }

    // ---------- 下载进度视图 ----------
    void drawDownloading() {
        int done = g_taskDoneCnt.load(), total = g_taskTotalCnt.load();
        // 速度：直接读原子变量（加锁会被下载线程卡住 UI）
        double spd = (double)g_taskBytesPerSec.load();
        long long got = g_taskBytesGot.load(), tot = g_taskBytesTotal.load();

        int lx = x() + 40, lw = w() - 80;
        draw_text(lx, y() + 40, lw - 200, 36, "正在下载", clr_text(), 22);

        // 右上角 X：隐藏下载界面（任务继续）
        int xb = x() + w() - 76, yb = y() + 32, xw = 32, xh = 32;
        bool hotX = inRect(xb, yb, xw, xh, Fl::event_x(), Fl::event_y());
        if (hotX) fill_round_rect(xb, yb, xw, xh, 6, fl_rgb_color(200, 60, 60));
        fl_color(hotX ? FL_WHITE : clr_dim());
        fl_line_style(FL_SOLID, 2);
        fl_line(xb + 10, yb + 10, xb + 22, yb + 22);
        fl_line(xb + 22, yb + 10, xb + 10, yb + 22);
        fl_line_style(0);
        draw_text_right(x(), y() + 40, lw, 36,
                        (std::to_string(done) + " / " + std::to_string(total)).c_str(),
                        clr_dim(), 15);

        int py = y() + 100, ph = 14;
        fill_round_rect(lx, py, lw, ph, 7, fl_rgb_color(42, 45, 52));
        double r = (tot > 0) ? (double)got / (double)tot
                             : (total > 0 ? (double)done / (double)total : 0.0);
        if (r > 1.0) r = 1.0;
        if (r > 0) {
            int fw = (int)(lw * r);
            if (fw < 4) fw = 4;
            fill_round_rect(lx, py, fw, ph, 7, clr_accent());
        }

        char s1[32], s2[32], line[80];
        auto fmtb = [](long long b, char* o, size_t n) {
            if (b >= 1048576)   snprintf(o, n, "%.1f MB", b / 1048576.0);
            else if (b >= 1024) snprintf(o, n, "%.1f KB", b / 1024.0);
            else                snprintf(o, n, "%lld B", b);
        };
        fmtb(got, s1, sizeof(s1));
        fmtb(tot, s2, sizeof(s2));
        char sp[32] = "";
        if (spd > 0) {
            if (spd >= 1048576)      snprintf(sp, sizeof(sp), "%.1f MB/s", spd / 1048576.0);
            else if (spd >= 1024)    snprintf(sp, sizeof(sp), "%.1f KB/s", spd / 1024.0);
            else                     snprintf(sp, sizeof(sp), "%.0f B/s", spd);
        }
        snprintf(line, sizeof(line), "%s / %s", s1, s2);
        draw_text(lx, py + 24, lw - 160, 28, line, clr_dim(), 14);
        if (sp[0]) draw_text_right(x(), py + 24, lw, 28, sp, clr_ok(), 14);

        std::string cur;
        {
            // 用 try_lock 避免被下载线程卡住（拿不到就跳过本帧）
            std::unique_lock<std::mutex> lk(g_taskMtx, std::try_to_lock);
            if (lk.owns_lock()) {
                for (auto& t : g_tasks) {
                    if (t.state == TS_DOWNLOADING) { cur = t.name; break; }
                }
            }
        }
        if (!cur.empty()) {
            std::string shown = cur.size() > 70 ? ("…" + cur.substr(cur.size() - 68)) : cur;
            draw_text(lx, py + 58, lw, 26, ("当前: " + shown).c_str(), clr_dim(), 13);
        }

        int bw = 120, bh = 40;
        int bx = x() + w() - 40 - bw, by = y() + h() - 30 - bh;
        bool paused = g_taskPaused.load();
        bool hot = inRect(bx, by, bw, bh, Fl::event_x(), Fl::event_y());
        fill_round_rect(bx, by, bw, bh, 8, hot ? clr_card_sel() : clr_card());
        draw_text_center(bx, by, bw, bh, paused ? "继续" : "暂停", clr_text(), 15);

        // 取消按钮（暂停左边）
        int cw2 = 100, ch2 = 40;
        int cx2 = bx - 16 - cw2, cy2 = by;
        bool hotC = inRect(cx2, cy2, cw2, ch2, Fl::event_x(), Fl::event_y());
        fill_round_rect(cx2, cy2, cw2, ch2, 8, hotC ? fl_rgb_color(200, 60, 60) : clr_card());
        draw_text_center(cx2, cy2, cw2, ch2, "取消", hotC ? FL_WHITE : clr_text(), 15);
    }

    void draw() override {
        // 每帧强制同步输入框可见性（防止 FLTK 的 show() 覆盖导致筛选框被挡）
        // 每帧强制同步控件可见性 + 位置（防止 FLTK 的 show() 覆盖）
        // ★ 取走后台线程拉到的加载器版本（否则下拉永远显示「无可用版本」）
        pollLoaderResult();
        syncSearchVisible();
        // ★ 统一走 maybeRebuild（源数据 / 筛选条件任一变化才重建）
        maybeRebuild();
        // ★ 先清整页背景（否则切标签时旧内容会残留，出现文字重叠）
        fill_round_rect(x(), y(), w(), h(), 0, clr_bg());

        // ★ 下载进行中：整页切换为进度视图
        // ★ 下载/安装期间（g_launching 覆盖解析阶段）都显示进度视图
        if ((g_launching.load() || g_taskActive.load()) && !g_dlViewHidden.load()) {
            drawDownloading(); return;
        }

        // ---------- 顶部标签：版本 / 模组（详情页不显示）----------
        if (!(dlTab == 0 && detailIdx >= 0)) {
            for (int i = 0; i < 2; ++i) {
                int tx, ty, tw, th;
                dlTabRect(i, tx, ty, tw, th);
                bool act = (dlTab == i);
                bool hot = inRect(tx, ty, tw, th, Fl::event_x(), Fl::event_y());
                fill_round_rect(tx, ty, tw, th, 6,
                                act ? clr_accent2() : (hot ? clr_card_sel() : clr_card()));
                draw_text_center(tx, ty, tw, th, i == 0 ? "版本" : "模组",
                                 act ? FL_WHITE : clr_dim(), 13);
            }
        }

        if (dlTab == 0) {
            if (detailIdx >= 0) drawDetail();
            else                drawList();
        } else {
            drawModTab();
        }

        PageBase::draw();
        drawScrollEnd();
        drawFadeOverlay();   // 切换淡入
    }

    void drawList() {
        int bx, by, bw, bh;
        toolbarRect(0, bx, by, bw, bh);
        bool hot = inRect(bx, by, bw, bh, Fl::event_x(), Fl::event_y());
        fill_round_rect(bx, by, bw, bh, 6, hot ? clr_card_sel() : clr_card());
        static const char* tn[] = { "正式版", "快照版", "远古版", "愚人节", "所有版本" };
        draw_text(bx + 10, by, bw - 34, bh, tn[filterType], clr_text(), 13);
        arrowDown(bx + bw - 16, by + bh / 2, clr_dim());

        // 刷新按钮
        {
            int rx, ry, rw, rh;
            refreshBtnRect(rx, ry, rw, rh);
            bool rHot = inRect(rx, ry, rw, rh, Fl::event_x(), Fl::event_y());
            bool busy = (g_mcVersState.load() == 1);
            fill_round_rect(rx, ry, rw, rh, 6, rHot ? clr_card_sel() : clr_card());
            int ccx = rx + rw / 2, ccy = ry + rh / 2;
            fl_color(busy ? clr_dim() : (rHot ? clr_accent() : clr_text()));
            fl_line_style(FL_SOLID, 2);
            fl_arc(ccx - 8, ccy - 8, 16, 16, 45, 405);
            fl_line_style(0);
            fl_begin_polygon();
            fl_vertex(ccx + 4, ccy - 9);
            fl_vertex(ccx + 10, ccy - 6);
            fl_vertex(ccx + 5, ccy - 2);
            fl_end_polygon();
        }

        int st = g_mcVersState.load();
        // 只在「正在拉取 + 列表还是空的」时显示百分比（拉完自动消失）
        bool showPct = (st == 1 && g_dlView.empty());
        if (showPct) {
            draw_text(bx + bw + 20, by, 400, bh,
                      pctText("正在获取版本清单", g_mcVersProg.load()).c_str(), clr_dim(), 12);
        }

        if (g_dlView.empty()) {
            std::string msg = showPct ? pctText("正在加载版本清单", g_mcVersProg.load())
                            : (st == 3) ? "没有获取到版本数据（检查网络）"
                                        : "没有匹配的版本";
            draw_text(x() + 20, y() + 120, w() - 40, 60, msg, clr_dim(), 13);
            return;
        }

        std::vector<McVer> all;
        snapshot(all);

        int top = y() + ITEM_TOP();
        int bot = y() + h() - 70;
        fl_push_clip(listX(), top, listW(), bot - top);

        for (int i = 0; i < (int)g_dlView.size(); ++i) {
            int iy = itemY(i);
            if (iy + ITEM_H < top || iy > bot) continue;

            int gi = g_dlView[i];
            if (gi < 0 || gi >= (int)all.size()) continue;
            const McVer& v = all[gi];

            bool sel = (i == selIdx);
            fill_round_rect(listX(), iy + 3, listW(), ITEM_H - 6, 8,
                            sel ? clr_card_sel() : clr_card());
            if (sel) fill_round_rect(listX() + 2, iy + 11, 3, ITEM_H - 22, 0, clr_accent2());

            draw_text(listX() + 18, iy + 3, listW() - 260, ITEM_H - 6,
                      v.id, sel ? clr_text() : clr_dim(), 15);
            draw_text_right(listX() + listW() - 200, iy + 3, 180, ITEM_H - 6,
                            v.date, clr_dim(), 12);
        }
        fl_pop_clip();

        // 滚动条（坐标由 listBarRect 统一计算，拖动命中用同一份）
        {
            int bx, by, bw2, bh;
            if (listBarRect(bx, by, bw2, bh))
                fill_round_rect(bx, by, bw2, bh, 3, clr_card_sel());
        }

        // ---------- 展开的筛选下拉（最后画，盖在列表上面） ----------
        if (filterDropOpen) {
            int bx2, by2, bw2, bh2;
            toolbarRect(0, bx2, by2, bw2, bh2);
            int ih = 30;
            int ly = by2 + bh2;
            static const char* tn2[] = { "正式版", "快照版", "远古版", "愚人节", "所有版本" };
            fill_round_rect(bx2, ly, bw2, 5 * ih + 8, 8, clr_card_sel());
            stroke_round_rect(bx2, ly, bw2, 5 * ih + 8, 8, clr_accent());
            for (int k = 0; k < 5; ++k) {
                int ky = ly + 4 + k * ih;
                bool hotK = inRect(bx2 + 2, ky, bw2 - 4, ih - 2, Fl::event_x(), Fl::event_y());
                if (hotK)                 fill_round_rect(bx2 + 2, ky, bw2 - 4, ih - 2, 5, clr_accent2());
                else if (k == filterType) fill_round_rect(bx2 + 2, ky, bw2 - 4, ih - 2, 5, clr_card());
                Fl_Color tc = hotK ? FL_WHITE : (k == filterType ? clr_ok() : clr_text());
                draw_text(bx2 + 12, ky, bw2 - 24, ih - 2, tn2[k], tc, 12);
            }
        }

        if (!g_status.empty())
            draw_text(x() + 20, y() + h() - 40, w() - 200, 24, g_status, clr_dim(), 12);
    }

    void drawDetail() {
        int bx, by, bw, bh;
        toolbarRect(1, bx, by, bw, bh);
        bool hotBack = inRect(bx, by, bw, bh, Fl::event_x(), Fl::event_y());
        fill_round_rect(bx, by, bw, bh, 6, hotBack ? clr_card_sel() : clr_card());
        draw_text_center(bx, by, bw, bh, "返回", clr_text(), 13);

        int cx = x() + 20, cw = w() - 40;

        // 标题
        draw_text(cx, y() + 66, cw - 120, 40, dId, clr_text(), 24);

        // 类型标签
        std::string tn = (dType == "release") ? "正式版"
                       : (dType == "snapshot") ? "快照版"
                       : (dType == "old_beta") ? "旧 Beta"
                       : (dType == "old_alpha") ? "旧 Alpha" : dType;
        int tagW = 62;
        fill_round_rect(cx, y() + 112, tagW, 22, 5,
                        (dType == "release") ? clr_ok() : clr_card_sel());
        draw_text_center(cx, y() + 112, tagW, 22, tn, FL_WHITE, 11);

        // 信息卡片
        int iy = y() + 150;
        int rowH = 34;
        struct KV { const char* k; std::string v; Fl_Color c; };
        std::vector<KV> rows;
        rows.push_back({ "发布日期", dDate, clr_text() });
        rows.push_back({ "加载器",   dLoader, clr_text() });

        if (!dJavaVer.empty())
            rows.push_back({ "需要 Java", dJavaVer + " 及以上", clr_text() });
        if (dLibCount > 0)
            rows.push_back({ "依赖库", std::to_string(dLibCount) + " 个", clr_text() });
        if (dSizeAssets > 0) {
            double mb = dSizeAssets / 1048576.0;
            char buf[64];
            snprintf(buf, sizeof(buf), "%.1f MB", mb);
            rows.push_back({ "客户端大小", buf, clr_text() });
        }

        for (size_t k = 0; k < rows.size(); ++k) {
            draw_text(cx, iy, 110, rowH, rows[k].k, clr_dim(), 13);
            draw_text(cx + 110, iy, cw - 110, rowH, rows[k].v, rows[k].c, 13);
            iy += rowH;
        }

        if (!detailErr.empty()) {
            draw_text(cx, iy + 10, cw, 30, detailErr, clr_err(), 12);
            iy += 40;
        }

        if (!detailLoaded && detailErr.empty())
            draw_text(cx, iy + 10, cw, 30, "正在读取版本信息…", clr_dim(), 12);

        // ---------- 加载器选择 ----------
        {
            draw_text(ldrX(), ldrRow1Y() - 24, 90, 22, "加载器", clr_dim(), 13);

            // ★ 第一行：主加载器（5 个）
            int btnY = ldrRow1Y();
            const char* mainLdr[5] = { "原版", "Fabric", "Quilt", "Forge", "NeoForge" };
            for (int i = 0; i < 5; ++i) {
                int px = ldrMainX(i);
                bool on  = (loaderSel == i);
                bool hot = inRect(px, btnY, LBW, LBH, Fl::event_x(), Fl::event_y());
                fill_round_rect(px, btnY, LBW, LBH, 6,
                                on ? clr_accent2() : (hot ? clr_card_sel() : clr_card()));
                draw_text_center(px, btnY, LBW, LBH, mainLdr[i], on ? (Fl_Color)FL_WHITE : clr_text(), 12);
            }

            // ★ 第二行：配件（2 个）
            int row2Y = ldrRow2Y();
            const char* addonNames[2] = { "QSL", "Fabric API" };
            for (int i = 0; i < 2; ++i) {
                int px = ldrAddonX(i);
                bool on  = (addonSel == i);
                bool hot = inRect(px, row2Y, ABW, LBH, Fl::event_x(), Fl::event_y());
                fill_round_rect(px, row2Y, ABW, LBH, 6,
                                on ? clr_ok() : (hot ? clr_card_sel() : clr_card()));
                draw_text_center(px, row2Y, ABW, LBH, addonNames[i],
                                 on ? (Fl_Color)FL_WHITE : clr_text(), 11);
            }

            // ===== 版本下拉（第二行右侧，两个独立下拉框）=====
            //   左：加载器版本（loaderSel>=1 时才画）
            //   右：配件版本（addonSel>=0 时才画）
            //   右：配件版本（addonSel>=0 时才画）
            //   两者互不覆盖，可以各自选各自的版本。
            int by2 = row2Y;
            int bh2 = LBH;
            int vw  = VW;

            // 通用绘制：一个下拉框 + 展开列表
            auto drawDrop = [&](int dx, const std::string& txt, Fl_Color tc,
                                bool warn, bool open,
                                const std::vector<std::string>& vs, int sel, int scroll) {
                bool hotV = inRect(dx, by2, vw, bh2, Fl::event_x(), Fl::event_y());
                fill_round_rect(dx, by2, vw, bh2, 6, hotV ? clr_card_sel() : clr_card());
                if (warn) stroke_round_rect(dx, by2, vw, bh2, 6, fl_rgb_color(230, 170, 70));
                draw_text(dx + 10, by2, vw - 34, bh2, txt, tc, 12);
                arrowSmall(dx + vw - 17, by2 + 14, clr_dim());
                if (!open) return;
                int n = (int)vs.size();
                int showN = n > 8 ? 8 : n; if (showN < 2) showN = 2;
                int lh  = showN * 26 + 8;
                int ly3 = by2 + bh2 + 2;
                if (ly3 + lh > y() + h() - 10) ly3 = by2 - lh - 2;
                fill_round_rect(dx, ly3, vw, lh, 8, clr_card_sel());
                stroke_round_rect(dx, ly3, vw, lh, 8,
                                  warn ? fl_rgb_color(230, 170, 70) : clr_accent());
                if (n == 0) {
                    draw_text(dx + 12, ly3 + 4, vw - 24, 26, "（空）", clr_dim(), 11);
                }
                for (int k = 0; k < showN; ++k) {
                    int i2 = k + scroll;
                    if (i2 < 0 || i2 >= n) continue;
                    int ry3 = ly3 + 4 + k * 26;
                    bool selV = (i2 == sel);
                    bool hovV = inRect(dx + 4, ry3, vw - 8, 26, Fl::event_x(), Fl::event_y());
                    if (selV || hovV)
                        fill_round_rect(dx + 4, ry3, vw - 8, 26, 4,
                                        selV ? (warn ? fl_rgb_color(180, 130, 50) : clr_accent2())
                                             : clr_card());
                    draw_text(dx + 12, ry3, vw - 24, 26, vs[i2],
                              selV ? (Fl_Color)FL_WHITE : clr_text(), 11);
                }
            };

            // ---------- ① 加载器版本下拉（左）----------
            if (loaderSel >= 1) {
                int lx2 = ldrVerX2();
                std::string vtext; Fl_Color vcol = clr_text();
                draw_text(lx2, by2 - 18, vw, 16, "加载器版本", clr_dim(), 11);
                bool notLoaded = (!ldrVersLoaded || ldrVersFor != loaderSel || ldrVersMc != dId);
                bool busy = (loaderSel < 7 && ldrBusy[loaderSel].load() == 1);
                if (notLoaded || busy)                          { vtext = "正在获取…"; vcol = clr_dim(); }
                else if (ldrSel >= 0 && ldrSel < (int)ldrVers.size()) vtext = ldrVers[ldrSel];
                else if (!ldrVersErr.empty())                   { vtext = ldrVersErr; vcol = clr_err(); }
                else                                            { vtext = "（无可用版本）"; vcol = clr_err(); }
                drawDrop(lx2, vtext, vcol, false, ldrVerOpen, ldrVers, ldrSel, ldrVerScroll);
            }

            // ---------- ② 配件版本下拉（右）----------
            if (addonSel >= 0) {
                const char* alab = (addonSel == 0) ? "QSL 版本" : "Fabric API 版本";
                int ax2 = addonVerX();
                std::string vtext; Fl_Color vcol = clr_text();
                draw_text(ax2, by2 - 18, vw, 16, alab, fl_rgb_color(230, 170, 70), 11);
                bool notLoaded = (!addonVersLoaded || addonVersFor != addonSel || addonVersMc != dId);
                bool busy = (ldrBusy[addonSel == 0 ? 5 : 6].load() == 1);
                if (notLoaded || busy)                               { vtext = "正在获取…"; vcol = clr_dim(); }
                else if (addonVerSel >= 0 && addonVerSel < (int)addonVers.size()) vtext = addonVers[addonVerSel];
                else if (!addonVersErr.empty())                      { vtext = addonVersErr; vcol = clr_err(); }
                else                                                 { vtext = "（无可用版本）"; vcol = clr_err(); }
                drawDrop(ax2, vtext, vcol, true, addonVerOpen, addonVers, addonVerSel, addonVerScroll);
            }
        }

        draw_text(cx, y() + h() - 78, cw - 200, 24,
                  "点右下角「下载并安装」把这个版本安装到本地", clr_dim(), 12);

        if (!g_status.empty())
            draw_text(cx, y() + h() - 40, cw - 200, 24, g_status, clr_dim(), 12);
    }
    // ==================== 模组页 ====================
    // 进入页面就按「当前实例的 MC 版本 + 加载器」自动拉热门模组

    void enterModTab() {
        if (!modAutoLoaded) {
            modAutoLoaded = true;
            doModSearch("");
        }
    }

    // 左侧分类栏
    static const int CAT_W = 148;

    // ===== 模组页工具栏统一坐标（绘制 / 点击 / 控件三处共用） =====
    void modToolbar(int& btnX, int& boxX, int& srcX, int& boxW) const {
        // 工具栏要避开顶部「版本/模组」标签（x+20 .. x+176）
        int cx = x() + 20 + 2 * (TAB_W + 6) + 8;   // = x + 184
        btnX = cx;                 // 搜索按钮
        boxX = cx + 84;            // 搜索框
        boxW = 240;
        srcX = boxX + boxW + 10;   // 来源切换
    }
    static const char* kCatNames[5];

    void catRect(int i, int& rx, int& ry, int& rw, int& rh) const {
        rw = CAT_W - 4;
        rh = 44;
        rx = x() + 16;
        ry = y() + 76 + i * (rh + 6);
    }

    void drawModTab() {
        // ★ 先取快照，后面全部用局部变量（避免后台线程 resize 导致崩溃）
        std::vector<ModHit> hits = snapshotModHits();
        bool inDetail = (modDetail >= 0 && modDetail < (int)hits.size());

        // ---------- 左侧分类栏（详情页隐藏） ----------
        if (!inDetail) {
            draw_text(x() + 16, y() + 52, CAT_W, 20, "分类", clr_dim(), 11);
            for (int i = 0; i < 5; ++i) {
                int rx, ry, rw, rh;
                catRect(i, rx, ry, rw, rh);
                bool act = (g_modCat == i);
                bool hot = inRect(rx, ry, rw, rh, Fl::event_x(), Fl::event_y());
                if (act) {
                    fill_round_rect(rx, ry, rw, rh, 8, clr_accent2());
                    fill_round_rect(rx, ry + 8, 4, rh - 16, 0, FL_WHITE);
                } else {
                    fill_round_rect(rx, ry, rw, rh, 8, hot ? clr_card_sel() : clr_card());
                }
                draw_text(rx + 18, ry, rw - 26, rh, kCatNames[i],
                          act ? FL_WHITE : clr_text(), act ? 15 : 14);
            }
        }

        // 内容区：详情页占满，列表页在分类栏右侧
        int cx = inDetail ? (x() + 24) : (x() + CAT_W + 16);
        int cw = inDetail ? (w() - 48) : (w() - CAT_W - 36);


        // ---------- 搜索按钮 / 搜索框 / 来源切换（统一坐标）----------
        int sy = y() + TOOLBAR_Y;
        int tBtnX, tBoxX, tSrcX, tBoxW;
        modToolbar(tBtnX, tBoxX, tSrcX, tBoxW);

        // 搜索按钮
        {
            int bbw = 76;
            bool hotB = inRect(tBtnX, sy, bbw, 32, Fl::event_x(), Fl::event_y());
            fill_round_rect(tBtnX, sy, bbw, 32, 6, hotB ? clr_accent() : clr_accent2());
            draw_text_center(tBtnX, sy, bbw, 32, "搜索", FL_WHITE, 13);
        }

        // 搜索框由 modSearch 控件绘制，这里只画底色（控件在其上）
        fill_round_rect(tBoxX, sy, tBoxW, 32, 6, clr_inputbg());

        // 来源下拉（全部 / Modrinth / CurseForge）
        {
            static const char* kSrcNames[3] = { "全部", "Modrinth", "CurseForge" };
            bool hotS = inRect(tSrcX, sy, 104, 32, Fl::event_x(), Fl::event_y());
            bool open = srcDropOpen;
            fill_round_rect(tSrcX, sy, 104, 32, 6,
                            (hotS || open) ? clr_card_sel() : clr_card());
            draw_text(tSrcX + 8, sy, 74, 32, kSrcNames[g_modSource], clr_text(), 12);
            arrowSmall(tSrcX + 104 - 16, sy + 16, clr_dim());
        }

        // ---------- 模组详情 ----------
        if (modDetail >= 0 && modDetail < (int)hits.size()) {
            drawModDetail(cx, cw);
            return;
        }

        // ---------- 当前实例信息 ----------
        std::string mc = CurrentMcVersion();
        std::string ldr = CurrentLoaderTag();
        std::string inst = (g_selVersion >= 0 && g_selVersion < (int)g_versions.size())
                         ? g_versions[g_selVersion] : "（未选择实例）";
        int top = y() + 62, bot = y() + h() - 30;

        // ---------- 顶部：当前分类 + 实例信息 + 返回 ----------
        draw_text(cx, top, 200, 22, kCatNames[g_modCat], clr_text(), 14);
        draw_text(cx + 90, top, cw - 260, 22,
                  "·  " + inst + "  ·  MC " + mc + " / " + ldr, clr_dim(), 11);

        int listTop = top + 26;
        int st = g_modState.load();

        if (hits.empty()) {
        std::string msg = (st == 1 && hits.empty()) ? pctText("正在获取模组列表", g_modProg.load())
                            : (st == 3) ? "没有找到模组（检查网络，或在搜索框输入关键词）"
                                        : "点「搜索」获取模组";
            draw_text(cx, listTop + 30, cw, 50, msg, clr_dim(), 13);
            return;
        }

        // ---------- 模组列表（可滚动） ----------
        const int ROW = 66;
        int contentH = (int)hits.size() * ROW;

        fl_push_clip(cx, listTop, cw, bot - listTop);
        for (int i = 0; i < (int)hits.size(); ++i) {
            int iy = listTop + i * ROW - modScroll;
            if (iy + ROW < listTop || iy > bot) continue;

            bool sel = (i == modSel);
            fill_round_rect(cx, iy + 3, cw, ROW - 8, 8,
                            sel ? clr_card_sel() : clr_card());
            if (sel) fill_round_rect(cx + 2, iy + 11, 3, ROW - 26, 0, clr_accent2());

            const ModHit& m = hits[i];

            // ★ 模组图标（32x32，左侧）
            {
                const int S = 32;
                int ix = cx + 8, iy2 = iy + (ROW - S) / 2;
                auto ic = GetModIcon(m.slug);
                if (ic) {
                    ic->draw(ix, iy2, S, S);
                } else {
                    fill_round_rect(ix, iy2, S, S, 4, fl_rgb_color(52, 56, 64));
                    std::string ini = m.title.empty() ? "?" : m.title.substr(0, 1);
                    draw_text_center(ix, iy2, S, S, ini.c_str(), clr_dim(), 14);
                    if (!m.iconUrl.empty()) {
                        RequestModIcon(m.slug, m.iconUrl);   // 入队，不开线程
                    }
                }
            }


            // 标题（限制宽度，超出由 draw_text 自动加 …）
            int textW = cw - 260;
            if (textW < 80) textW = 80;
            draw_text(cx + 48, iy + 6, textW, 24, m.title, clr_text(), 15);

            // 简介（截断，不越界）
            std::string desc = m.desc;
            if (desc.size() > 84) desc = desc.substr(0, 82) + "…";
            draw_text(cx + 48, iy + 30, textW, 22, desc, clr_dim(), 11);

            // 下载量
            draw_text_right(cx, iy + 6, cw - 24, 24,
                            formatDownloads(m.downloads), clr_dim(), 11);

            // ★ 来源标签（Modrinth / CurseForge）
            {
                const char* srcName = m.source == 1 ? "CurseForge" : "Modrinth";
                Fl_Color srcCol = m.source == 1 ? fl_rgb_color(255, 140, 60)    // CF 橙色
                                                : fl_rgb_color(110, 200, 120);  // MR 绿色
                int tw = (int)fl_width(srcName) + 14;
                int lx = cx + cw - 100 - tw;   // 选择按钮左侧
                if (lx < cx + textW + 20) lx = cx + textW + 20;
                int ly = iy + 8;
                fill_round_rect(lx, ly, tw, 18, 4, srcCol);
                draw_text_center(lx, ly, tw, 18, srcName, FL_WHITE, 10);
            }

            // 选择按钮
            int dbx = cx + cw - 90, dby = iy + 14, dbw = 74, dbh = 30;
            bool hotD = inRect(dbx, dby, dbw, dbh, Fl::event_x(), Fl::event_y());
            fill_round_rect(dbx, dby, dbw, dbh, 6,
                            hotD ? clr_accent() : clr_accent2());
            draw_text_center(dbx, dby, dbw, dbh, "选择", FL_WHITE, 12);
        }
        fl_pop_clip();

        drawScrollbar(cx, cw, listTop, bot, contentH, modScroll);

        if (!g_status.empty())
            draw_text(cx, y() + h() - 26, cw - 160, 22, g_status, clr_dim(), 11);
        // ★ 来源下拉展开列表：必须画在所有内容之后，否则会被模组卡片盖住
        if (srcDropOpen) {
            int tBtnX, tBoxX, tSrcX, tBoxW;
            modToolbar(tBtnX, tBoxX, tSrcX, tBoxW);
            static const char* kSrcNames[3] = { "全部", "Modrinth", "CurseForge" };
            int sy2 = y() + TOOLBAR_Y;
            int ih = 32, ly = sy2 + 36;
            fill_round_rect(tSrcX, ly, 104, 3 * ih + 8, 8, clr_card_sel());
            stroke_round_rect(tSrcX, ly, 104, 3 * ih + 8, 8, clr_accent());
            for (int k = 0; k < 3; ++k) {
                int ky = ly + 4 + k * ih;
                bool hotK = inRect(tSrcX + 2, ky, 100, ih - 2, Fl::event_x(), Fl::event_y());
                if (hotK)                 fill_round_rect(tSrcX + 2, ky, 100, ih - 2, 5, clr_accent2());
                else if (k == g_modSource) fill_round_rect(tSrcX + 2, ky, 100, ih - 2, 5, clr_card());
                Fl_Color tc = hotK ? FL_WHITE : (k == g_modSource ? clr_ok() : clr_text());
                draw_text(tSrcX + 12, ky, 88, ih - 2, kSrcNames[k], tc, 12);
            }
        }
    }

    void drawModDetail(int cx, int cw) {
        // ★ 先取快照，避免后台线程 resize 时悬垂引用
        std::vector<ModHit> hits = snapshotModHits();
        if (modDetail < 0 || modDetail >= (int)hits.size()) { modDetail = -1; return; }
        const ModHit& m = hits[modDetail];

        // 返回
        int bbx = x() + w() - 110, bby = y() + TOOLBAR_Y, bbw = 90, bbh = 32;
        bool hotBack = inRect(bbx, bby, bbw, bbh, Fl::event_x(), Fl::event_y());
        fill_round_rect(bbx, bby, bbw, bbh, 6, hotBack ? clr_card_sel() : clr_card());
        draw_text_center(bbx, bby, bbw, bbh, "返回", clr_text(), 13);

        // ★ 模组图标（64x64，左侧大图）
        {
            const int S = 64;
            int ix = cx, iy2 = y() + 58;
            auto ic = GetModIcon(m.slug);
            if (ic) {
                ic->draw(ix, iy2, S, S);
            } else {
                fill_round_rect(ix, iy2, S, S, 8, fl_rgb_color(52, 56, 64));
                std::string ini = m.title.empty() ? "?" : m.title.substr(0, 1);
                draw_text_center(ix, iy2, S, S, ini.c_str(), clr_dim(), 26);
                if (!m.iconUrl.empty()) {
                        RequestModIcon(m.slug, m.iconUrl);   // 入队，不开线程
                }
            }
        }

        // 标题（图标右侧）
        draw_text(cx + 76, y() + 62, cw - 200, 34, m.title, clr_text(), 20);

        // 简介（限制两行高度）
        std::string desc = m.desc;
        if (desc.size() > 120) desc = desc.substr(0, 118) + "…";
        draw_text(cx + 76, y() + 98, cw - 96, 44, desc, clr_dim(), 12);

        // 元信息（含来源）
        std::string mc = CurrentMcVersion();
        std::string ldr = CurrentLoaderTag();
        draw_text(cx, y() + 146, cw, 22,
                  std::string("来源 ") + (m.source == 1 ? "CurseForge" : "Modrinth") +
                  "    ·    下载量 " + formatDownloads(m.downloads) +
                  "    ·    当前实例 MC " + mc + " / " + ldr,
                  clr_dim(), 12);
        // ---------- 前置库（只有真正需要才显示）----------
        int depRows = 0;
        {
            std::lock_guard<std::mutex> lk(g_modVerMutex);
            if (modVerSel >= 0 && modVerSel < (int)g_modVerFiles.size()) {
                auto& deps = g_modVerFiles[modVerSel].requiredDeps;
                depRows = (int)deps.size();
                if (depRows > 0) {
                    int dy = y() + 172;
                    draw_text(cx, dy, 240, 22, "需要前置 (" + std::to_string(depRows) + ")", fl_rgb_color(255, 180, 90), 12);
                    std::string names;
                    for (size_t k = 0; k < deps.size() && k < 4; ++k) {
                        if (!names.empty()) names += "  ·  ";
                        names += deps[k].name.empty() ? deps[k].projectId.substr(0, 8) : deps[k].name;
                    }
                    if (deps.size() > 4) names += "  …";
                    draw_text(cx + 100, dy, cw - 110, 22, names, clr_text(), 12);
                }
            }
        }

        // ---------- 版本列表 ----------
        int vtop = y() + (depRows > 0 ? 208 : 180);
        draw_text(cx, vtop, 240, 24,
                  "可选版本 (" + std::to_string(g_modVerNames.size()) + ")" +
                  (g_modVerState.load() == 1 ? "  正在获取…" : ""),
                  clr_dim(), 13);

        int vst = g_modVerState.load();
        int listTop = vtop + 28;
        int listBot = y() + h() - 80;

        // 只在「正在拉取且还没有数据」时显示百分比
        if (vst == 1 && g_modVerNames.empty()) {
            draw_text(cx, listTop + 10, cw, 30,
                      pctText("正在获取版本列表", g_modProg.load()).c_str(), clr_dim(), 12);
        } else if (g_modVerNames.empty()) {
            draw_text(cx, listTop + 10, cw, 50,
                      "没有适配当前版本（" + mc + " / " + ldr + "）的模组文件",
                      clr_err(), 12);
        } else {
            const int rowH = 36;
            int contentH = (int)g_modVerNames.size() * rowH;

            fl_push_clip(cx, listTop, cw, listBot - listTop);
            for (int i = 0; i < (int)g_modVerNames.size(); ++i) {
                int ry = listTop + i * rowH - modVerScroll;
                if (ry + rowH < listTop || ry > listBot) continue;

                bool sel = (i == modVerSel);
                bool hot = inRect(cx, ry, cw, rowH - 4, Fl::event_x(), Fl::event_y());

                fill_round_rect(cx, ry, cw, rowH - 4, 6,
                                sel ? clr_card_sel() : (hot ? clr_card_sel() : clr_card()));
                if (sel) fill_round_rect(cx + 2, ry + 6, 3, rowH - 16, 0, clr_accent2());

                // 版本号（限制宽度）
                std::string vn = g_modVerNames[i];
                if (vn.size() > 60) vn = vn.substr(0, 58) + "…";

                // 是否推荐（匹配当前实例版本）
                bool rec = false;
                std::string gv, ld;
                {
                    std::lock_guard<std::mutex> lk(g_modVerMutex);
                    if (i < (int)g_modVerFiles.size()) {
                        rec = g_modVerFiles[i].recommended;
                        gv  = g_modVerFiles[i].gver;
                        ld  = g_modVerFiles[i].loader;
                    }
                }

                // 右侧：MC 版本 + 加载器
                std::string meta = gv;
                if (!ld.empty()) meta += (meta.empty() ? "" : " · ") + ld;
                if (!meta.empty())
                    draw_text_right(cx, ry, cw - 100, rowH - 4, meta, clr_dim(), 10);

                draw_text(cx + 70, ry, cw - 180, rowH - 4, vn,
                          sel ? clr_text() : clr_dim(), 12);

                // 推荐标记
                if (rec) {
                    int bw = (int)fl_width("推荐") + 14;
                    int bx2 = cx + 16;   // 放最左边，不挡右侧版本号
                    fill_round_rect(bx2, ry + 6, bw, 20, 4, fl_rgb_color(80, 180, 100));
                    draw_text_center(bx2, ry + 6, bw, 20, "推荐", FL_WHITE, 10);
                }
            }

            drawScrollbar(cx, cw, listTop, listBot, contentH, modVerScroll);
            fl_pop_clip();   // ★ 必须与上面的 fl_push_clip 配对，否则后续绘制全被裁剪
        }

        // ---------- 下载按钮 ----------
        // 版本列表后台加载完成后，默认选中第一个（否则按钮一直是灰的）
        if (modVerSel < 0 && !g_modVerNames.empty()) { modVerSel = 0; redraw(); }
        int dbx = x() + w() - 170, dby = y() + h() - 60, dbw = 150, dbh = 42;
        bool canDl = (modVerSel >= 0 && modVerSel < (int)g_modVerFiles.size());
        bool hotD = canDl && inRect(dbx, dby, dbw, dbh, Fl::event_x(), Fl::event_y());
        fill_round_rect(dbx, dby, dbw, dbh, 8,
                        canDl ? (hotD ? clr_accent() : clr_accent2()) : clr_card());
        draw_text_center(dbx, dby, dbw, dbh, "下载并安装",
                         canDl ? FL_WHITE : clr_dim(), 14);

        if (!g_status.empty())
            draw_text(cx, y() + h() - 40, cw - 200, 24, g_status, clr_dim(), 12);
    }

    // 通用滚动条
    // 统一滚动条：几何计算（绘制与拖动共用）
    bool scrollbarGeom(int top, int bot, int contentH, int scroll,
                       int& bx, int& by, int& bw2, int& bh, int& maxS) {
        int vis = bot - top;
        if (contentH <= vis || vis < 10) return false;
        bh = vis * vis / contentH;
        if (bh < 30) bh = 30;
        if (bh > vis) bh = vis;
        maxS = contentH - vis;
        if (maxS < 1) return false;
        bw2 = 6;
        bx  = x() + w() - 10;
        by  = top + (vis - bh) * scroll / maxS;
        if (by < top) by = top;
        if (by + bh > bot) by = bot - bh;
        return true;
    }

    void drawScrollbar(int /*cx*/, int /*cw*/, int top, int bot, int contentH, int scroll) {
        int bx, by, bw2, bh, maxS;
        if (!scrollbarGeom(top, bot, contentH, scroll, bx, by, bw2, bh, maxS)) return;
        fill_round_rect(bx, by, bw2, bh, 3, clr_card_sel());
    }
    // ---------- 拖动滚动条（模组列表 / 模组版本列表）----------
    int  draggingWhich = -1;

    bool modListGeom(int& top, int& bot, int& contentH) {
        top = y() + 62 + 26;
        bot = y() + h() - 30;
        { std::lock_guard<std::mutex> lk(g_modHitsMutex); contentH = (int)g_modHits.size() * 66; }
        return contentH > 0;
    }
    bool modVerListGeom(int& top, int& bot, int& contentH) {
        top = y() + 180 + 28;
        bot = y() + h() - 80;
        contentH = (int)g_modVerNames.size() * 36;
        return contentH > 0;
    }

    bool handleAnyScrollbar(int e, int mx2, int my2) {
        auto hitTest = [&](int which, int& bx, int& by, int& bh, int& maxS, int& top, int& bot) -> bool {
            int contentH = 0;
            if (which == 0) { if (!modListGeom(top, bot, contentH))     return false; }
            else            { if (!modVerListGeom(top, bot, contentH))  return false; }
            int bw2;
            int sc = (which == 0) ? modScroll : modVerScroll;
            return scrollbarGeom(top, bot, contentH, sc, bx, by, bw2, bh, maxS);
        };

        if (e == FL_PUSH && Fl::event_button() == FL_LEFT_MOUSE) {
            for (int w = 0; w < 2; ++w) {
                int bx, by, bh, maxS, top, bot;
                if (!hitTest(w, bx, by, bh, maxS, top, bot)) continue;
                if (mx2 >= bx - 8 && mx2 <= bx + 14 && my2 >= by - 4 && my2 <= by + bh + 4) {
                    draggingWhich = w;
                    if (my2 < by || my2 > by + bh) {   // 点在滑块外：跳转
                        int avail = (bot - top) - bh;
                        if (avail > 0) {
                            int v = (my2 - top - bh / 2) * maxS / avail;
                            if (v < 0) v = 0;
                            if (v > maxS) v = maxS;
                            if (w == 0) modScroll = v; else modVerScroll = v;
                            redraw();
                        }
                    }
                    return true;
                }
            }
            return false;
        }
        if (draggingWhich >= 0 && (e == FL_DRAG || e == FL_MOVE)) {
            int bx, by, bh, maxS, top, bot;
            if (hitTest(draggingWhich, bx, by, bh, maxS, top, bot)) {
                int avail = (bot - top) - bh;
                if (avail > 0) {
                    int v = (my2 - top - bh / 2) * maxS / avail;
                    if (v < 0) v = 0;
                    if (v > maxS) v = maxS;
                    if (draggingWhich == 0) modScroll = v; else modVerScroll = v;
                    redraw();
                }
            }
            return true;
        }
        if (draggingWhich >= 0 && e == FL_RELEASE) {
            draggingWhich = -1;
            redraw();
            return true;
        }
        return false;
    }

    // 触发模组搜索（UI 线程同步，1~2 秒）
    void doModSearch(const std::string& q) {
        std::string query = q;
        if (query.empty() && modSearch) query = safe_str(modSearch->value());
        modQuery = query;

        g_modState = 1;
        g_modProg = 10;
        // ★ 爬升线程：搜索期间每 100ms +1%，最高到 48%
        std::thread([]() {
            for (int i = 0; i < 40 && g_modState.load() == 1; ++i) {
                std::this_thread::sleep_for(std::chrono::milliseconds(100));
                int cur = g_modProg.load();
                if (cur >= 10 && cur < 48) g_modProg = cur + 1;
            }
        }).detach();
    Log("[进度-模组] = 10");
        { std::lock_guard<std::mutex> lk(g_modHitsMutex); g_modHits.clear(); }
        modSel = -1;
                    modDetail = -1;
                    modVerSel = -1;
                    modVerScroll = 0;   // ★ 重置滚动，避免下次打开残留位置
        modErr.clear();
        redraw();

        // ★ 后台搜索（不阻塞 UI，切到模组页不卡）
        int gen = ++g_modGen;
        std::thread([query, gen]() { FetchModSearchThread(query, gen); }).detach();
    }

    // 打开模组详情并拉取版本
    void openModDetail(int idx) {
        std::vector<ModHit> hits = snapshotModHits();   // ★ 快照
        if (idx < 0 || idx >= (int)hits.size()) return;
        modDetail = idx;
        modVerSel = -1;
        modVerScroll = 0;
        modDetailSlug = hits[idx].slug;
        { std::lock_guard<std::mutex> lk(g_modVerMutex); g_modVerNames.clear(); g_modVerFiles.clear(); }

        // ★ 后台拉取版本列表（不阻塞 UI，避免点开就卡）
        int gen = ++g_modVerGen;
        std::string slug = modDetailSlug;
        std::thread([slug, gen]() { FetchModVersThread(slug, gen); }).detach();
        redraw();
    }

    // 下载选中的模组版本
    void installModVersion() {
        if (modVerSel < 0 || modVerSel >= (int)g_modVerFiles.size()) return;
        const ModFile& mf = g_modVerFiles[modVerSel];
        std::string url  = mf.url;
        std::string fnam = mf.name;
        if (url.empty() || fnam.empty()) return;

        // ★ 弹资源管理器式文件夹选择框，选择模组下载位置（默认指向当前实例 mods）
        std::string targetDir;
        {
            std::string cur = InstanceModsDir().u8string();
            if (!PickFolderAt(g_hwnd, targetDir, "选择模组下载位置", cur)) return;
        }

        { auto hits = snapshotModHits(); if (modDetail >= 0 && modDetail < (int)hits.size()) g_modDetailTitle = hits[modDetail].title; }
        // ★ 复用全局下载进度视图（和启动下载同一套 UI/暂停/取消）
        g_progCur = 0; g_progTotal = 0; g_dlBytes = 0;
        g_dlTarget = U8ToW(g_modDetailTitle);
        TaskReset();
        g_launching = true;
        g_dlCancel = false;
        g_dlViewHidden = false;
        g_taskPaused = false;
        g_taskBytesPerSec = 0;
        std::thread([url, fnam, targetDir]() { InstallModVersionThread(url, fnam, targetDir); }).detach();
        g_status = L"正在下载：" + U8ToW(fnam);
        PageDownload* self = this;
        Fl::awake([](void* p) { auto* pg = (PageDownload*)p; if (pg) pg->redraw(); }, self);
        redraw();
    }

    static std::string formatDownloads(long long n) {
        if (n >= 100000000) return std::to_string(n / 100000000) + "亿+";
        if (n >= 10000) {
            char buf[32];
            snprintf(buf, sizeof(buf), "%.1f万", n / 10000.0);
            return buf;
        }
        return std::to_string(n);
    }



    static void arrowSmall(int cx, int cy, Fl_Color c) {
        fl_color(c);
        fl_begin_polygon();
        fl_vertex(cx - 4, cy - 2);
        fl_vertex(cx + 4, cy - 2);
        fl_vertex(cx,     cy + 3);
        fl_end_polygon();
    }

    static void arrowDown(int cx, int cy, Fl_Color c) {
        fl_color(c);
        fl_begin_polygon();
        fl_vertex(cx - 5, cy - 3);
        fl_vertex(cx + 5, cy - 3);
        fl_vertex(cx,     cy + 4);
        fl_end_polygon();
    }

    // ---------- 事件 ----------
    int handle(int e) override {
        // ★ 下载进行中：处理暂停 / 取消 / 隐藏按钮
        if ((g_launching.load() || g_taskActive.load()) && !g_dlViewHidden.load()) {
            if (e == FL_PUSH) {
                int mx2 = Fl::event_x(), my2 = Fl::event_y();
                // X 隐藏
                if (inRect(x() + w() - 76, y() + 32, 32, 32, mx2, my2)) {
                    g_dlViewHidden = true; redraw(); return 1;
                }
                // 暂停 / 继续
                int bw = 120, bh = 40;
                int bx = x() + w() - 40 - bw, by = y() + h() - 30 - bh;
                if (inRect(bx, by, bw, bh, mx2, my2)) {
                    g_taskPaused = !g_taskPaused.load();
                    Log(std::string("[下载] ") + (g_taskPaused.load() ? "暂停" : "继续"));
                    redraw(); return 1;
                }
                // 取消
                int cw2 = 100, ch2 = 40;
                int cx2 = bx - 16 - cw2, cy2 = by;
                if (inRect(cx2, cy2, cw2, ch2, mx2, my2)) {
                    g_dlCancel = true;
                    g_cancelLaunch = true;
                    Log("[下载] 用户取消");
                    // ★ 先 TaskReset（它会把 g_taskActive 设回 true），再复位
                    TaskReset();
                    g_launching = false;
                    g_taskActive = false;
                    g_dlViewHidden = false;
                    g_taskPaused = false;
                    g_taskBytesPerSec = 0;
                    // 立刻重绘并强制刷新（不等 ui_tick 周期）
                    if (g_dlPill) g_dlPill->redraw();
                    if (g_win) g_win->redraw();
                    redraw();
                    Fl::flush();
                    return 1;
                }
            }
            if (e == FL_MOVE || e == FL_ENTER || e == FL_LEAVE) { redraw(); return 1; }
            return 1;
        }
        // ===== 通用滚动：滚动条拖动 + 滚轮 =====
        // 版本列表自绘滚动条拖动（优先于其他判断）
        if (dlTab == 0 && detailIdx < 0) {
            if (handleListBar(e, Fl::event_x(), Fl::event_y())) return 1;
        }
        // ★ 模组页的两个滚动条（列表 / 版本列表）
        if (dlTab == 1) {
            if (handleAnyScrollbar(e, Fl::event_x(), Fl::event_y())) return 1;
        }
        // ★ 先给子控件（输入框）机会，否则它们永远收不到 PUSH，无法获得焦点
        if (e == FL_PUSH || e == FL_DRAG || e == FL_RELEASE ||
            e == FL_KEYBOARD || e == FL_KEYUP || e == FL_FOCUS || e == FL_UNFOCUS) {
            if (PageBase::handle(e)) return 1;
        }

        int mx = Fl::event_x(), my = Fl::event_y();

        // ★ 加载器/配件版本下拉展开时：滚轮滚动列表
        if (e == FL_MOUSEWHEEL && detailIdx >= 0) {
            auto scrollList = [&](int dx, const std::vector<std::string>& vs,
                                  bool& open, int& sc) -> int {
                if (!open) return -1;
                int n = (int)vs.size();
                int showN = n > 8 ? 8 : n; if (showN < 2) showN = 2;
                int lh  = showN * 26 + 8;
                int row2Y = ldrRow2Y();
                int ly3 = row2Y + LBH + 2;
                if (ly3 + lh > y() + h() - 10) ly3 = row2Y - lh - 2;
                int ex = Fl::event_x(), ey = Fl::event_y();
                int vw = ldrVerW();
                if (ex >= dx && ex < dx + vw && ey >= ly3 && ey < ly3 + lh) {
                    sc -= Fl::event_dy();
                    int maxSc = n - showN;
                    if (maxSc < 0) maxSc = 0;
                    if (sc < 0) sc = 0;
                    if (sc > maxSc) sc = maxSc;
                    redraw();
                    return 1;
                }
                return -1;
            };
            if (ldrVerOpen   && scrollList(ldrVerX2(), ldrVers,   ldrVerOpen,   ldrVerScroll)   == 1) return 1;
            if (addonVerOpen && scrollList(addonVerX(), addonVers, addonVerOpen, addonVerScroll) == 1) return 1;
        }

        // 移动类事件不改状态（只在 PUSH 里处理点击）
        if (e != FL_PUSH || Fl::event_button() != FL_LEFT_MOUSE) {
            // ★ 直接按坐标控制光标：在输入框矩形内 = I 形，否则 = 箭头
            if (e == FL_MOVE) {
                int mmx = Fl::event_x(), mmy = Fl::event_y();
                bool overIn = false;
                auto check = [&](RoundInput* w) {
                    if (!w || w->hidden_ || !w->visible()) return;
                    if (mmx >= w->x() && mmx < w->x() + w->w() &&
                        mmy >= w->y() && mmy < w->y() + w->h()) overIn = true;
                };
                check(search); check(modSearch);
                fl_cursor(overIn ? FL_CURSOR_INSERT : FL_CURSOR_DEFAULT);
                return 1;
            }
            if (e == FL_MOUSEWHEEL) {
                int dy = Fl::event_dy();
                // ① 版本列表（dlTab 0，非详情）
                if (dlTab == 0 && detailIdx < 0) {
                    int maxS = maxScroll();
                    if (maxS > 0) {
                        scroll += dy * (ITEM_H + ITEM_GAP);
                        if (scroll < 0) scroll = 0;
                        if (scroll > maxS) scroll = maxS;
                        redraw();
                    }
                    return 1;
                }
                // ② 模组列表（dlTab 1，非详情）
                if (dlTab == 1 && modDetail < 0) {
                    int listTop, bot, contentH;
                    if (modListGeom(listTop, bot, contentH)) {
                        int maxS = contentH - (bot - listTop);
                        if (maxS < 0) maxS = 0;
                        modScroll += dy * 40;
                        if (modScroll < 0) modScroll = 0;
                        if (modScroll > maxS) modScroll = maxS;
                        redraw();
                    }
                    return 1;
                }
                // ③ 模组详情里的版本列表
                if (dlTab == 1 && modDetail >= 0) {
                    int listTop, bot, contentH;
                    if (modVerListGeom(listTop, bot, contentH)) {
                        int maxS = contentH - (bot - listTop);
                        if (maxS < 0) maxS = 0;
                        modVerScroll += dy * 40;
                        if (modVerScroll < 0) modVerScroll = 0;
                        if (modVerScroll > maxS) modVerScroll = maxS;
                        redraw();
                    }
                    return 1;
                }
            }
            return PageBase::handle(e);
        }

        // ========== 顶部标签：版本 / 模组（详情页不响应）==========
        if (!(dlTab == 0 && detailIdx >= 0)) {
            for (int i = 0; i < 2; ++i) {
                int tx, ty, tw, th;
                dlTabRect(i, tx, ty, tw, th);
                if (inRect(tx, ty, tw, th, mx, my)) {
                    dlTab = i;
                    syncSearchVisible();
                    if (dlTab == 1) enterModTab();
                    redraw();
                    return 1;
                }
            }
        }

        // ========== 模组页点击 ==========
        if (dlTab == 1) {

            // ---------- 左侧分类栏 ----------
            for (int k = 0; k < 5; ++k) {
                int rx, ry, rw, rh;
                catRect(k, rx, ry, rw, rh);
                if (inRect(rx, ry, rw, rh, mx, my)) {
                    if (g_modCat != k) {
                        g_modCat = k;
                        doModSearch(modSearch ? safe_str(modSearch->value()) : "");
                    }
                    return 1;
                }
            }

            int cx = x() + CAT_W + 16, cw = w() - CAT_W - 36;

            // 模组详情里的返回
            if (modDetail >= 0) {
                int bbx = x() + w() - 110, bby = y() + TOOLBAR_Y, bbw = 90, bbh = 32;
                if (inRect(bbx, bby, bbw, bbh, mx, my)) {
                    modDetail = -1;
                    modVerSel = -1;
                    modVerScroll = 0;   // ★ 重置滚动，避免下次打开残留位置
                    redraw();
                    return 1;
                }
                // 版本选择
                // 版本选择（与 drawModDetail 完全对齐）
                int vtop = y() + 180;
                int listTop = vtop + 28;
                int listBot = y() + h() - 80;
                const int rowH = 36;
                for (int i = 0; i < (int)g_modVerNames.size(); ++i) {
                    int ry = listTop + i * rowH - modVerScroll;
                    if (ry + rowH < listTop || ry > listBot) continue;
                    if (inRect(cx, ry, cw, rowH - 4, mx, my)) {
                        modVerSel = i;
                        redraw();
                        return 1;
                    }
                }
                // 下载按钮
                int dbx = x() + w() - 170, dby = y() + h() - 60, dbw = 150, dbh = 42;
                if (inRect(dbx, dby, dbw, dbh, mx, my)) {
                    installModVersion();
                    return 1;
                }
                return 1;
            }

            // 搜索按钮 / 来源切换（统一坐标）
            int sy = y() + TOOLBAR_Y;
            int tBtnX, tBoxX, tSrcX, tBoxW;
            modToolbar(tBtnX, tBoxX, tSrcX, tBoxW);
            if (inRect(tBtnX, sy, 76, 32, mx, my)) {
                doModSearch("");
                return 1;
            }
            // 先判断是否点在下拉展开的选项上
            if (srcDropOpen) {
                int ly = sy + 36;
                for (int k = 0; k < 3; ++k) {
                    int ky = ly + 4 + k * 32;
                    if (inRect(tSrcX + 2, ky, 100, 30, mx, my)) {
                        srcDropOpen = false;
                        if (g_modSource != k) {
                            g_modSource = k;
                            doModSearch(modSearch ? safe_str(modSearch->value()) : "");
                        }
                        redraw();
                        return 1;
                    }
                }
            }
            if (inRect(tSrcX, sy, 104, 32, mx, my)) {
                srcDropOpen = !srcDropOpen;   // 只切换展开状态
                redraw();
                return 1;
            }

            // ---------- 模组卡片 / 选择按钮 ----------
            std::vector<ModHit> hits = snapshotModHits();   // ★ 快照
            int top = y() + 62;
            int listTop = top + 26;   // 与 drawModTab 保持一致
        for (int i = 0; i < (int)hits.size(); ++i) {
                int iy = listTop + i * 66 - modScroll;
                if (iy + 60 < listTop) continue;
                if (iy > y() + h() - 30) break;

                int dbx = cx + cw - 90, dby = iy + 14, dbw = 74, dbh = 30;
                if (inRect(dbx, dby, dbw, dbh, mx, my)) {
                    modSel = i;
                    openModDetail(i);
                    return 1;
                }
                if (inRect(cx, iy + 3, cw, 58, mx, my)) {
                    modSel = i;
                    openModDetail(i);
                    return 1;
                }
            }
            return 1;
        }
        // ========== 版本页点击 ==========
        if (dlTab == 0) {
            // MC 版本详情页：返回按钮
            if (detailIdx >= 0) {
                int bx, by, bw, bh;
                toolbarRect(1, bx, by, bw, bh);
                if (inRect(bx, by, bw, bh, mx, my)) {
                    detailIdx = -1;
                    syncSearchVisible();
                    redraw();
                    return 1;
                }
            }

            // ========== 详情页的加载器 / 版本下拉（优先处理）==========
            if (detailIdx >= 0) {
                int cx = x() + 20, cw = w() - 40;
                // ★ 全部使用与绘制相同的共享坐标
                int row1Y = ldrRow1Y(), row2Y = ldrRow2Y();
                int vx = ldrVerX(), vw = ldrVerW(), bh2 = LBH;

                // ---------- 版本下拉已展开：先处理列表点击 ----------
                // ★ 两个下拉框各自独立：先判断点的是哪一个的列表
                {
                    auto hitList = [&](int dx, const std::vector<std::string>& vs, int& sel,
                                       int& scroll, bool& open) -> int {
                        if (!open) return -1;
                        int n = (int)vs.size();
                        int showN = n > 8 ? 8 : n; if (showN < 2) showN = 2;
                        int lh  = showN * 26 + 8;
                        int ly3 = row2Y + bh2 + 2;
                        if (ly3 + lh > y() + h() - 10) ly3 = row2Y - lh - 2;
                        if (mx >= dx && mx < dx + vw && my >= ly3 && my < ly3 + lh) {
                            int k  = (my - ly3 - 4) / 26;
                            int i2 = k + scroll;
                            if (i2 >= 0 && i2 < n) { sel = i2; open = false; redraw(); }
                            return 1;
                        }
                        open = false;
                        redraw();
                        return 1;
                    };
                    if (ldrVerOpen) {
                        int r = hitList(ldrVerX2(), ldrVers, ldrSel, ldrVerScroll, ldrVerOpen);
                        if (r == 1) return 1;
                    }
                    if (addonVerOpen) {
                        int r = hitList(addonVerX(), addonVers, addonVerSel, addonVerScroll, addonVerOpen);
                        if (r == 1) return 1;
                    }
                }

                // ---------- 主加载器（第一行，5 个）----------
                for (int i = 0; i < 5; ++i) {
                    int px = ldrMainX(i);
                    if (inRect(px, row1Y, LBW, LBH, mx, my)) {
                        if (loaderSel != i) {
                            loaderSel = i;
                            loaderDropOpen = false;
                            ldrVerOpen = false;
                            ldrVersLoaded = false;
                            ldrVers.clear();
                            ldrSel = -1;
                            ldrVersErr.clear();
                            if (i >= 1) loadLoaderVersions();
                            // ★ 加载器与配件一一对应：配件只认它自己的加载器
                            if (addonSel == 0 && i != 2) addonSel = -1;   // QSL 只认 Quilt
                            if (addonSel == 1 && i != 1) addonSel = -1;   // Fabric API 只认 Fabric
                        }
                        redraw();
                        return 1;
                    }
                }

                // ---------- 配件（第二行，2 个，点击切换）----------
                for (int i = 0; i < 2; ++i) {
                    int px = ldrAddonX(i);
                    if (inRect(px, row2Y, ABW, LBH, mx, my)) {
                        int want = (addonSel == i) ? -1 : i;
                        // ★ 一一对应：选配件时把主加载器切成它唯一匹配的那个
                        int needLdr = (want == 0) ? 2 : (want == 1 ? 1 : -1);   // QSL→Quilt, FabAPI→Fabric
                        if (needLdr > 0 && loaderSel != needLdr) {
                            loaderSel = needLdr;
                            loaderDropOpen = false; ldrVerOpen = false;
                            ldrVersLoaded = false; ldrVers.clear(); ldrSel = -1; ldrVersErr.clear();
                            loadLoaderVersions();
                        }
                        addonSel = want;
                        // 选了配件就拉配件自己的版本（清掉旧的）
                        addonVerOpen = false;
                        if (want >= 0) {
                            if (!(addonVersLoaded && addonVersFor == want && addonVersMc == dId)) {
                                addonVers.clear(); addonVerSel = -1; addonVersErr.clear();
                                loadLoaderVersions(true, want);
                            }
                        }
                        redraw();
                        return 1;
                    }
                }

                // ---------- 点版本框 → 展开对应那个下拉 ----------
                //   ① 加载器版本下拉（左，loaderSel>=1 才有）
                if (loaderSel >= 1 && inRect(ldrVerX2(), row2Y, vw, bh2, mx, my)) {
                    if (ldrVers.empty()) loadLoaderVersions();
                    ldrVerOpen = !ldrVerOpen;
                    ldrVerScroll = 0;
                    addonVerOpen = false;
                    redraw();
                    return 1;
                }
                //   ② 配件版本下拉（右，addonSel>=0 才有）
                if (addonSel >= 0 && inRect(addonVerX(), row2Y, vw, bh2, mx, my)) {
                    if (addonVers.empty()) loadLoaderVersions(true, addonSel);
                    addonVerOpen = !addonVerOpen;
                    addonVerScroll = 0;
                    ldrVerOpen = false;
                    redraw();
                    return 1;
                }
            }

            // 返回按钮（详情页）
            if (detailIdx >= 0) {
                int bx, by, bw, bh;
                toolbarRect(1, bx, by, bw, bh);
                if (inRect(bx, by, bw, bh, mx, my)) {
                    detailIdx = -1;
                    redraw();
                    return 1;
                }
            }

            // ---------- 版本类型下拉 ----------
            int bx, by, bw, bh;
            toolbarRect(0, bx, by, bw, bh);

            // 刷新按钮
            {
                int rx, ry, rw, rh;
                refreshBtnRect(rx, ry, rw, rh);
                if (inRect(rx, ry, rw, rh, mx, my)) {
                    if (g_mcVersState.load() != 1) {
                        g_mcVersState = 1;
                        g_mcVersProg = 0;
                        SetStatus(L"正在刷新版本清单…");
                        std::thread([]() {
                            try { std::locale::classic(); } catch (...) {}
                            FetchManifestThread();
                        }).detach();
                        redraw();
                    }
                    return 1;
                }
            }

            // 展开时：先判断点在哪一项
            if (filterDropOpen) {
                int ih = 30;
                if (mx >= bx && mx < bx + bw && my >= by + bh && my < by + bh + 5 * ih) {
                    int k = (my - by - bh) / ih;
                    if (k >= 0 && k < 5) {
                        filterType = k;
                        filterDropOpen = false;
                        rebuild();
                        return 1;
                    }
                }
                filterDropOpen = false;
                redraw();
                return 1;
            }

            if (inRect(bx, by, bw, bh, mx, my)) {
                filterDropOpen = true;
                redraw();
                return 1;
            }

            // 列表项
            if (detailIdx < 0 && my >= y() + ITEM_TOP() && my < y() + h() - 70) {
                int i = (my - y() - ITEM_TOP() + scroll) / (ITEM_H + ITEM_GAP);
                if (i >= 0 && i < (int)g_dlView.size()) {
                    openDetail(i);
                    return 1;
                }
            }
            return 1;
        }

    }

};

const char* PageDownload::kCatNames[5] = {
    "Mod", "整合包", "数据包", "资源包", "光影包"
};

// PageDownload 静态成员定义（供后台加载器线程使用）
std::atomic<int>  PageDownload::ldrBusy[7];
std::mutex        PageDownload::ldrMutex;
std::vector<std::string> PageDownload::ldrResult;
std::string       PageDownload::ldrResultErr;
int               PageDownload::ldrResultKind = -1;
std::atomic<int>  PageDownload::ldrResultReady{ 0 };

const char* PageDownload::kLoaderNames[7] = {
    "原版", "Fabric", "Quilt", "Forge", "NeoForge", "QSL", "Fabric API"
};



// ============================ 实例页 ============================
class PageInstance : public PageBase {
public:
    RowList* list = nullptr;
    RoundButton* btnRefresh = nullptr;
    RoundButton* btnLaunch = nullptr;

    PageInstance(int W, int H) : PageBase(W, H) {
        list = new RowList(0, 0, W - 40, H - 150);
        list->setRowHeight(48);
        list->setDrawer([this](RowList* self, int idx, int rx, int ry, int rw, int rh, bool sel) {
            fill_round_rect(rx, ry + 4, rw, rh - 8, 8, sel ? clr_card_sel() : clr_card());
            if (sel) fill_round_rect(rx + 2, ry + 10, 3, rh - 20, 0, clr_accent2());
            draw_text(rx + 18, ry + 4, rw - 36, rh - 8, self->label(idx),
                      sel ? clr_text() : clr_dim(), 15);
        });
        list->callback([](Fl_Widget* w, void*) {
            int i = ((RowList*)w)->value();
            if (i >= 0 && i < (int)g_versions.size()) {
                g_selVersion = i;
                SetStatus(L"已切换到实例：" + U8ToW(g_versions[i]));
            }
        });
        addTo(this, list, 20, 56);

        btnRefresh = new RoundButton(0, 0, 100, 32, "刷新");
        btnRefresh->callback([](Fl_Widget*, void* d) {
    ReloadVersions();
            ((PageInstance*)d)->refresh();
            SetStatus(L"实例列表已刷新");
        }, this);
        addTo(this, btnRefresh, W - 120, 14);

        btnLaunch = new RoundButton(0, 0, 150, 42, "启动此实例", true);
        btnLaunch->callback([](Fl_Widget*, void*) { launchSelected(); });
        addTo(this, btnLaunch, W - 170, H - 60);

        end();
        refresh();
    }

    void resize(int X, int Y, int W, int H) override {
        PageBase::resize(X, Y, W, H);
        if (list)       list->resize(X + 20, Y + 56, W - 40, H - 150);
        if (btnRefresh) btnRefresh->resize(X + W - 120, Y + 14, 100, 32);
        if (btnLaunch)  btnLaunch->resize(X + W - 170, Y + H - 60, 150, 42);
    }

    void refresh() override {
        if (!list) return;
        list->clear();
        for (auto& v : g_versions) list->add(v);
        list->value(g_selVersion);
        redraw();
    }


    int handle(int e) override {
        // 通用滚动：滚动条拖动 + 滚轮
        if (handlePageBar(e, Fl::event_x(), Fl::event_y())) return 1;
        if (handlePageWheel(e, Fl::event_dy())) return 1;
        return PageBase::handle(e);
    }


    void draw() override {
        fill_round_rect(x(), y(), w(), h(), 0, clr_bg());
        drawScrollBegin();
        draw_text(x() + 20, y() + 16, 300, 28,
                  "实例 (" + std::to_string(g_versions.size()) + ")", clr_text(), 15);
        if (g_versions.empty())
            draw_text(x() + 20, y() + 90, 600, 24,
                      "没有找到实例，请在「设置」里检查游戏目录", clr_err(), 13);
        if (!g_status.empty())
            draw_text(x() + 20, y() + h() - 40, w() - 200, 24, g_status, clr_dim(), 12);
        PageBase::draw();
        drawScrollEnd();
        drawFadeOverlay();   // 切换淡入
    }
};

// ============================ 用户页 ============================
class ModeBtn : public Fl_Button {
public:
    int idx_;
    ModeBtn(int X, int Y, int W, int H, const char* L, int i)
        : Fl_Button(X, Y, W, H, L), idx_(i) { box(FL_NO_BOX); }
    void draw() override {
        bool act = (idx_ == g_userMode);
        bool hot = (Fl::belowmouse() == this);
        fill_round_rect(x(), y(), w(), h(), 8, (act || hot) ? clr_card_sel() : clr_card());
        draw_text_center(x(), y(), w(), h(), label() ? label() : "",
                         act ? clr_text() : clr_dim(), 15);
    }
};

// ★ 是否允许「换皮肤」：
//   只有离线账号的皮肤完全由本地决定（游戏直接读本地皮肤文件）。
//   微软账号的皮肤由 Mojang 账号档案决定，外置/第三方账号由认证服务器
//   （littleskin 等）的 skin API 决定 —— 这两种在本地换图不会生效，
//   所以按钮直接不显示，避免用户点了没反应以为卡死。
static bool AccountCanChangeSkin(int idx) {
    if (idx < 0 || idx >= (int)g_cfg.accounts.size()) return false;
    return g_cfg.accounts[idx].type == "offline";
}

class PageUser : public PageBase {
public:
    ModeBtn* modeBtn[3] = { nullptr, nullptr, nullptr };
    RoundInput* edServer = nullptr;
    RoundInput* edUser   = nullptr;
    RoundInput* edPass   = nullptr;
    RoundButton* btnGo   = nullptr;
    RowList* accList     = nullptr;
    int lastMode_        = -1;

    PageUser(int W, int H) : PageBase(W, H) {
        const char* names[3] = { "第三方登录", "离线登录", "微软登录" };
        for (int i = 0; i < 3; ++i) {
            modeBtn[i] = new ModeBtn(0, 0, 140, 36, names[i], i);
            modeBtn[i]->callback([](Fl_Widget* w, void* d) {
                g_userMode = ((ModeBtn*)w)->idx_;
                ((PageUser*)d)->syncMode();
                Fl::flush();   // 立即重绘，避免旧控件残影叠在标签上
            }, this);
            addTo(this, modeBtn[i], 30 + i * 150, 20);
        }

        edServer = new RoundInput(0, 0, 340, 34);
        edServer->value("https://littleskin.cn/api/yggdrasil");
        addTo(this, edServer, 110, 84);

        edUser = new RoundInput(0, 0, 260, 34);
        edUser->value(g_cfg.playerName.c_str());
        addTo(this, edUser, 110, 130);

        edPass = new RoundInput(0, 0, 260, 34);
        edPass->type(FL_SECRET_INPUT);
        addTo(this, edPass, 110, 176);

        btnGo = new RoundButton(0, 0, 150, 40, "登录", true);
        btnGo->callback([](Fl_Widget*, void* d) { ((PageUser*)d)->doLogin(); }, this);
        addTo(this, btnGo, 110, 226);

        accList = new RowList(0, 0, 320, H - 120);
        accList->setRowHeight(46);

// 行内图标按钮：刷新 / 换皮肤 / 删除，均为 28x28
        // ★ 「换皮肤」只对离线账号显示：微软/外置账号皮肤由认证服务器决定，
        //   本地换图不会生效。非离线账号时该按钮整体不绘制，
        //   刷新/删除按钮保持原位（不挪动，避免点错）。
        accList->setDrawer([](RowList* self, int idx, int rx, int ry, int rw, int rh, bool sel) {
            fill_round_rect(rx, ry + 3, rw, rh - 6, 6, sel ? clr_card_sel() : clr_card());
            if (sel) fill_round_rect(rx + 2, ry + 8, 3, rh - 16, 0, clr_accent2());

            // ★ 注意：这里的 X 是画布绝对坐标，必须加 rx
            const int ICON_BTN = 28, ICON_GAP = 6, ICON_RIGHT = 10;
            int delBase  = rw - ICON_RIGHT - ICON_BTN;
            int skinBase = delBase - ICON_GAP - ICON_BTN;
            int refBase  = skinBase - ICON_GAP - ICON_BTN;
            int delX  = rx + delBase;
            int skinX = rx + skinBase;
            int refX  = rx + refBase;

            // ---------- 头像（32x32，MC 皮肤头部）----------
            int avSize = 32;
            int avX = rx + 10;
            int avY = ry + (rh - avSize) / 2;
            {
                // 直接用账号列表里的名字，避免 Fl_Widget::label() 重载歧义
                std::string aname = (idx >= 0 && idx < (int)g_cfg.accounts.size())
                                  ? g_cfg.accounts[idx].name : std::string();
                auto av = GetAvatar(aname);   // shared_ptr，绘制期间不会被释放
                if (av) av->draw(avX, avY, avSize, avSize);
                else    fill_round_rect(avX, avY, avSize, avSize, 4, fl_rgb_color(60, 63, 70));
                // 用矩形描边代替圆角描边（避免 fl_line_style 状态影响后续绘制）
                fl_color(clr_card_sel());
                fl_rect(avX, avY, avSize, avSize);
            }

            // ---------- 名字（头像右侧）----------
            int nmX = avX + avSize + 10;
            std::string nname = (idx >= 0 && idx < (int)g_cfg.accounts.size())
                              ? g_cfg.accounts[idx].name : std::string("?");
            fl_line_style(0, 0);   // 确保线型状态干净
            {
                // ★ 名字限制在 [nmX, refX-8] 之间，超出用省略号截断，
                //   否则长名字会盖住右边的刷新/换皮肤/删除图标按钮。
                int nmW = refX - 8 - nmX;
                if (nmW < 24) nmW = 24;
                fl_font(FL_HELVETICA, 14);
                std::string shown = ((int)fl_width(nname.c_str()) <= nmW)
                                  ? nname : utf8_ellipsize(nname, 14, nmW);
                fl_color(sel ? clr_text() : clr_dim());
                int byy = ry + 3 + ((rh - 6) + (int)fl_height()) / 2 - (int)fl_descent();
                fl_draw(shown.c_str(), nmX, byy);
            }

            int by = ry + (rh - ICON_BTN) / 2;

            // 刷新（蓝色调）
            {
                bool hot = inRectRaw(refX, by, ICON_BTN, ICON_BTN);
                fill_round_rect(refX, by, ICON_BTN, ICON_BTN, 6,
                                hot ? clr_accent() : fl_rgb_color(64, 72, 92));
                drawIconRefresh(refX + ICON_BTN / 2, by + ICON_BTN / 2, 14,
                                hot ? FL_WHITE : fl_rgb_color(120, 170, 255));
            }
            // 换皮肤（绿色调）—— 仅离线账号显示
            if (AccountCanChangeSkin(idx)) {
                bool hot = inRectRaw(skinX, by, ICON_BTN, ICON_BTN);
                fill_round_rect(skinX, by, ICON_BTN, ICON_BTN, 6,
                                hot ? clr_accent() : fl_rgb_color(70, 76, 88));
                drawIconBrush(skinX + ICON_BTN / 2, by + ICON_BTN / 2, 14,
                              hot ? FL_WHITE : clr_ok());
            }
            // 删除（红色调）
            {
                bool hot = inRectRaw(delX, by, ICON_BTN, ICON_BTN);
                fill_round_rect(delX, by, ICON_BTN, ICON_BTN, 6,
                                hot ? fl_rgb_color(220, 70, 70) : fl_rgb_color(88, 56, 58));
                drawIconTrash(delX + ICON_BTN / 2, by + ICON_BTN / 2, 14,
                              hot ? FL_WHITE : clr_err());
            }
        });

        // 命中判定：3=刷新 2=换皮肤 1=删除 0=非按钮
        // ★ 换皮肤只对「离线账号」开放：微软/外置账号的皮肤由认证服务器决定，
        //   本地换图既不会上传也不会生效，按钮留着只会让人白点。
        //   这里改成：非离线账号时按钮布局不变，但「换皮肤」区域不命中。
        accList->setHitTester([](RowList* self, int row, int relX, int rowW) -> int {
            const int ICON_BTN = 28, ICON_GAP = 6, ICON_RIGHT = 10;
            int delX  = rowW - ICON_RIGHT - ICON_BTN;
            int skinX = delX - ICON_GAP - ICON_BTN;
            int refX  = skinX - ICON_GAP - ICON_BTN;
            if (relX >= refX  && relX < refX  + ICON_BTN) return 3;   // 刷新
            if (AccountCanChangeSkin(row) &&
                relX >= skinX && relX < skinX + ICON_BTN) return 2;   // 换皮肤（仅离线）
            if (relX >= delX  && relX < delX  + ICON_BTN) return 1;   // 删除
            return 0;
        });

        // 按钮点击
        PageUser* self = this;
        accList->setBtnCallback([self](RowList*, int row, int btn) {
            if (row < 0 || row >= (int)g_cfg.accounts.size()) return;

            if (btn == 3) {
                // ---- 刷新这个账号（重新读取并切到活动状态）----
                SelectAccount(row);
                self->refresh();
                SetStatus(L"已刷新账户：" + U8ToW(g_cfg.accounts[row].name));
                self->redraw();
            } else if (btn == 1) {
                std::string name = g_cfg.accounts[row].name;
                RemoveAccount(row);
                SetStatus(L"已删除账户：" + U8ToW(name));
                self->refresh();
            } else if (btn == 2) {
                Fl_Native_File_Chooser fc;
                fc.title("选择皮肤文件（64x64 或 64x32 的 PNG）");
                fc.type(Fl_Native_File_Chooser::BROWSE_FILE);
                fc.filter("PNG 图片\t*.png\n所有文件\t*.*");
                if (fc.show() != 0) return;
                std::string path = fc.filename();
                if (path.empty()) return;

                std::wstring err;
                std::string acctNm = g_cfg.accounts[row].name;
                if (ApplySkin(path, err, acctNm)) {
                    // 备份旧值：ApplySkin 内部会把 g_cfg.skinPath 指向新文件，
                    // 但这里要保证「这个账号」的 skin 字段也指向新皮肤。
                    std::string newSkin = g_cfg.skinPath;
                    g_cfg.accounts[row].skin = newSkin;
                    // ★ 激活账号也要同步：否则 ApplyActiveAccount() 下一次
                    //   切回来时又会用旧路径覆盖掉刚换的皮肤。
                    if (g_cfg.activeAcc == row) g_cfg.skinPath = newSkin;
                    SaveConfig();
                    SetStatus(L"皮肤已更换：" + U8ToW(acctNm));

                    // ★ 用「本地皮肤 → 同步重建」替换原来的 gen 方案：
                    //   原方案先 ++gen 再起线程，只要并发刷新在跑，
                    //   新头像就会被 gen 校验丢弃，表现就是「换了没变化」。
                    ClearAvatar(acctNm);
                    RebuildAvatarFromLocalAsync(acctNm, newSkin);
                    if (self) self->redraw();
                } else {
                    SetStatus(L"皮肤更换失败：" + err);
                }
                self->redraw();
            }
        });

        accList->callback([](Fl_Widget* w, void*) {
            int i = ((RowList*)w)->value();
            if (i >= 0 && i < (int)g_cfg.accounts.size()) {
                SelectAccount(i);
                SetStatus(L"已切换账户：" + U8ToW(g_cfg.accounts[i].name));
            }
        });

        addTo(this, accList, W - 350, 84);

        end();
        syncMode();
        refresh();
    }

    void resize(int X, int Y, int W, int H) override {
        PageBase::resize(X, Y, W, H);
        for (int i = 0; i < 3; ++i)
            if (modeBtn[i]) modeBtn[i]->resize(X + 30 + i * 150, Y + 20, 140, 36);
        if (edServer) edServer->resize(X + 110, Y + 84, 340, 34);
        if (edUser)   edUser->resize(X + 110, Y + 130, 260, 34);
        if (edPass)   edPass->resize(X + 110, Y + 176, 260, 34);
        if (btnGo)    btnGo->resize(X + 110, Y + 226, 150, 40);
        if (accList)  accList->resize(X + W - 350, Y + 84, 320, H - 120);
    }

    void syncMode() {
        lastMode_ = g_userMode;
        bool third = (g_userMode == 0);
        bool ms    = (g_userMode == 2);

        // ★ 隐藏方式：只翻转 hidden_ 标志（RoundInput 的 draw/handle 开头直接 return）。
        //   不再 position(-9999)：那样会把输入框永久挪走，切回模式时没恢复坐标，
        //   控件就叠在标签上，过一会儿反复 restore 才跳回去。
        if (edServer) edServer->hidden_ = !third;
        if (edPass)   edPass->hidden_   = !third;
        if (edUser)   edUser->hidden_   = ms;   // 第三方 / 离线都要填用户名
        if (btnGo) {
            btnGo->label(third ? "登录" : (ms ? "开始微软登录" : "创建账号"));
        }
        for (int i = 0; i < 3; ++i) if (modeBtn[i]) modeBtn[i]->redraw();
        redraw();
    }

    void onShown() override {
        // ★ 进入用户页时同步登录方式：只翻 hidden_ 标志，不挪坐标
        syncMode();
    }

    void doLogin() {
        if (g_userMode == 0) {
            std::string srv = edServer ? safe_str(edServer->value()) : "";
            std::string usr = edUser ? safe_str(edUser->value()) : "";
            std::string pwd = edPass ? safe_str(edPass->value()) : "";
            if (srv.empty() || usr.empty()) { SetStatus(L"服务器地址和用户名不能为空"); redraw(); return; }
            SetStatus(L"正在登录…");
            redraw();
            std::thread([srv, usr, pwd]() {
                std::string err;
                if (ThirdPartyLogin(srv, usr, pwd, err)) SetStatus(L"登录成功：" + U8ToW(g_cfg.authName));
                else                                     SetStatus(L"登录失败：" + U8ToW(err));
            }).detach();
        } else if (g_userMode == 1) {
            std::string usr = edUser ? safe_str(edUser->value()) : "";
            if (usr.empty()) { SetStatus(L"玩家名不能为空"); redraw(); return; }
            CreateOfflineAccount(usr);
            refresh();   // ★ 立即刷新账号列表，不用切页面
            SetStatus(L"已创建离线账户：" + U8ToW(usr));
        } else {
            SetStatus(L"正在启动微软登录…");
            redraw();
            std::thread([]() { MicrosoftLoginThread(); }).detach();
        }
        redraw();
    }

    void refresh() override {
        if (lastMode_ != g_userMode) syncMode();
        if (accList) {
            accList->clear();
            for (auto& a : g_cfg.accounts) {
                const char* ty = a.type == "microsoft" ? "微软"
                               : a.type == "thirdparty" ? "外置" : "离线";
                accList->add(a.name, ty);
            }
            accList->value(g_cfg.activeAcc);
        }
        redraw();
    }

    // 内容高度：内容超出窗口时启用滚动（PageUser）
    int contentHeight() override {
        int need = 330;
        if (accList) {
            int listNeed = (int)g_cfg.accounts.size() * accList->rowHeight() + 160;
            if (listNeed > need) need = listNeed;
        }
        return need > h() ? need : h();   // 账号多时才滚
    }

    int handle(int e) override {
        // 通用滚动：滚动条拖动 + 滚轮
        if (handlePageBar(e, Fl::event_x(), Fl::event_y())) return 1;
        if (handlePageWheel(e, Fl::event_dy())) return 1;
        return PageBase::handle(e);
    }


    void draw() override {
        fill_round_rect(x(), y(), w(), h(), 0, clr_bg());
        drawScrollBegin();

        bool third = (g_userMode == 0);
        int rx = x() + 110;
        int lx = x() + 30;
        if (third) {
            draw_text(lx, y() + 84, 80, 34, "服务器", clr_dim(), 13);
            draw_text(lx, y() + 130, 80, 34, "用户名", clr_dim(), 13);
            draw_text(lx, y() + 176, 80, 34, "密码", clr_dim(), 13);
        } else if (g_userMode == 1) {
            draw_text(lx, y() + 130, 80, 34, "玩家名", clr_dim(), 13);
        } else {
            // ★ 提示放在三个选项卡按钮下方。按钮占 y+20 ~ y+56，
            //   原来画在 y+40 会直接压住「微软登录」按钮。
            //   微软模式下输入框从 y+130 开始，所以 y+70 这段是空的。
            draw_text(lx, y() + 70, w() - 60, 30,
                      "微软登录会打开浏览器，按提示输入验证码完成授权。", clr_dim(), 13);
        }



        PageBase::draw();
        drawScrollEnd();

        // ★ 底部固定信息：在滚动区之外绘制（不随页面滚动移动）
        draw_text(x() + 30, y() + h() - 200, 200, 22,
                  "账户 (" + std::to_string(g_cfg.accounts.size()) + ")", clr_dim(), 12);
        if (!g_status.empty())
            draw_text(x() + 30, y() + h() - 40, w() - 60, 24, g_status, clr_dim(), 12);

        drawFadeOverlay();   // 切换淡入
    }
};

// ============================ 设置页 ============================
//  纯自绘：点整行任意位置都能展开下拉；内存/线程可直接手动输入数字
// ★ 注意：PageSettings 自行管理滚动（rowY() 里已减 pageScroll），
//    不使用基类的 drawScrollBegin/End 框架，否则会双重偏移。
class PageSettings : public PageBase {
public:
    int openDrop = -1;      // -1=无  0=游戏目录 1=Java 2=下载源 3=窗口 4=隔离
    bool draggingSlider = false;   // 滑条是否正在拖动
    int dropScroll = 0;
    std::vector<Cand> dirCands, javaCands;
    std::string jvCache_, jvFor_;
    // 当前活动实例（供全局鼠标钩子使用）
    static PageSettings* active;

    // 全局鼠标钩子：滑条拖动时绕过 FLTK 的控件内派发
    static int globalHook(int e) {
        if (!active) return 0;
        // ★ 双重保险：不在设置页时直接放行，避免切页后输入框失灵
        if (g_curPage != P_SETTINGS) return 0;
        if (!active->visible()) return 0;   // ★ 切页瞬间的兜底

        // ===== 数字输入中：全局接管键盘 =====
        if (active->editing >= 0) {
            if (e == FL_KEYBOARD) {
                int k = Fl::event_key();
                if (k == FL_Enter || k == FL_KP_Enter) { active->commitEdit(); return 1; }
                if (k == FL_Escape) { active->editing = -1; active->editBuf.clear(); active->redraw(); return 1; }
                if (k == FL_BackSpace) {
                    if (!active->editBuf.empty()) active->editBuf.pop_back();
                    active->redraw(); return 1;
                }
                if (k == FL_Delete) { active->editBuf.clear(); active->redraw(); return 1; }
                const char* tx = Fl::event_text();
                if (tx && *tx) {
                    for (const char* q = tx; *q; ++q)
                        if (active->editing >= 2) {
                            if (*q >= 0x20 && *q < 0x7F && active->editBuf.size() < 200) active->editBuf += *q;
                        } else {
                            if (*q >= 0x30 && *q <= 0x39 && active->editBuf.size() < 6) active->editBuf += *q;
                        }
                    active->redraw();
                }
                return 1;
            }
                if (e == FL_PUSH) {
                    // ★ 与 handle() 用同一套判定：整行都算「在编辑区内」
                    // 之前只看字段框，点标签会重复 commit，造成事件被双重吃掉
                    int fx, fw;
                    active->fieldRect(fx, fw);
                    int ry0 = active->y() + active->rowY(PageSettings::ROW_MEM);
                    int rowX = active->x() + 30;
                    int rowW = active->x() + active->w() - 24 - rowX;
                    if (rowW < 100) rowW = 100;
                    bool onRow = PageSettings::inRect(rowX, ry0, rowW, 34, Fl::event_x(), Fl::event_y());
                    if (!onRow) { active->commitEdit(); }
                }
            return 0;
        }

        // ===== 滑条拖动中：接管鼠标移动 =====
        if (!active->draggingSlider) return 0;
        if (e == FL_DRAG || e == FL_MOVE) {
            int fx, fw;
            active->fieldRect(fx, fw);
            active->sliderFromX(Fl::event_x(), fx, fw);
            return 1;
        }
        if (e == FL_PUSH) {
            // ★ 拖动中吞掉按下，但必须同时清理状态，否则 handle 收不到会残留
            active->draggingSlider = false;
            SaveConfig();
            active->redraw();
            return 1;
        }
        if (e == FL_RELEASE) {
            active->draggingSlider = false;
            SaveConfig();
            active->redraw();
            return 1;
        }
        return 0;
    }


    // 数字输入状态：-1=无  0=内存  1=线程
    int editing = -1;
    std::string editBuf;

    static const int LABEL_W = 110;
    static const int FIELD_X = 130;
    static const int FIELD_W = 380;
    static const int ROW_H   = 46;
    static const int ROW_TOP = 76;
    static const int ARROW_W = 30;

    // 0=游戏目录 1=Java 2=内存 3=线程 4=下载源 5=窗口 6=隔离
    // 7=额外JVM参数 8=额外游戏参数 9=CF中转站 10=authlib
    static const int ROW_DIR = 0, ROW_JAVA = 1, ROW_MEM = 2,
                     ROW_THREAD = 3, ROW_SRC = 4, ROW_WIN = 5, ROW_ISO = 6,
                     ROW_JVM = 7, ROW_GAMEARG = 8;
    static const int ROW_COUNT = 9;

    static const char* kSourceOpts[3];
    static const char* kWinOpts[3];
    static const char* kIsoOpts[3];

    PageSettings(int W, int H) : PageBase(W, H) { end(); }

    // 行 y 坐标（含滚动偏移）
    int rowY(int i) const { return ROW_TOP + i * ROW_H - pageScroll; }

    // 物理内存（MB）
    static long long totalRamMB() {
        MEMORYSTATUSEX ms{};
        ms.dwLength = sizeof(ms);
        if (GlobalMemoryStatusEx(&ms)) return (long long)(ms.ullTotalPhys / 1048576ULL);
        return 8192;
    }

    // 推荐内存：物理内存 × 50%，夹在 1024 ~ 该机器上限之间
    static int recommendedMem() {
        long long ram = totalRamMB();
        long long rec = ram / 2;
        if (rec > 32768) rec = 32768;
        long long lo = 1024;
        if (rec < lo) rec = lo;
        // 向上取到 512 的倍数，更好看
        rec = ((rec + 511) / 512) * 512;
        return (int)rec;
    }

    static bool inRect(int rx, int ry, int rw, int rh, int mx, int my) {
        return mx >= rx && mx < rx + rw && my >= ry && my < ry + rh;
    }

    void reload() {
        RefreshDirCands();
        dirCands = g_dirCands;
        RefreshJavaCands();
        javaCands = g_javaCands;
        jvFor_.clear(); jvCache_.clear();
    }

    // 页面切换时复位下拉/编辑状态（防止切走后残留导致「没点自己展开」）
    void onShown() override {
        openDrop = -1;
        dropScroll = 0;
        editing = -1;
        editBuf.clear();
        draggingSlider = false;
        redraw();
    }

    void resetState() {
        openDrop = -1;
        dropScroll = 0;
        editing = -1;
        editBuf.clear();
        draggingSlider = false;
        redraw();
    }

    void onHidden() override { resetState(); }

    void refresh() override {
        if (dirCands.empty() && javaCands.empty()) reload();
        redraw();
    }

    std::string javaVerText() {
        if (g_cfg.javaPath.empty()) return "";
        if (jvFor_ != g_cfg.javaPath) {
            jvFor_ = g_cfg.javaPath;
            jvCache_ = JavaVersionOf(fs::u8path(g_cfg.javaPath));
        }
        return jvCache_;
    }

    int dropCount() const {
        switch (openDrop) {
            case ROW_DIR:  return (int)dirCands.size();
            case ROW_JAVA: return (int)javaCands.size();
            case ROW_SRC:  return 3;
            case ROW_WIN:  return 3;
            case ROW_ISO:  return 3;
            default: return 0;
        }
    }

    void fieldRect(int& fx, int& fw) const {
        fx = x() + FIELD_X;
        fw = FIELD_W;
        if (fx + fw > x() + w() - 24) fw = x() + w() - 24 - fx;
        if (fw < 160) fw = 160;
    }

    // 内容总高度：7 行 + 标题 + 底部按钮 + 间距
    int contentHeight() override {
        // 末尾留出底部按钮的高度，保证最后一行能滚到按钮上方
        return ROW_TOP + ROW_COUNT * ROW_H + 96;
    }

    // 统一的滚轮
    bool pageWheel(int e, int dy) { return handlePageWheel(e, dy); }

    // ============ 绘制 ============
    void draw() override {
        fill_round_rect(x(), y(), w(), h(), 0, clr_bg());

        int fx, fw;
        fieldRect(fx, fw);

        draw_text(x() + 30, y() + 26, 300, 30, "设置", clr_text(), 20);

        const char* labels[ROW_COUNT] = {
            "游戏目录", "Java 路径", "最大内存", "下载线程", "下载源", "窗口模式", "版本隔离",
            "额外 JVM 参数", "额外游戏参数"
        };

        // 行区域裁剪：内容超出时只在可视区内绘制（底部按钮固定）
        int rowsTop = y() + 66;
        int rowsBot = y() + h() - 76;
        fl_push_clip(x(), rowsTop, w(), rowsBot - rowsTop);

        for (int i = 0; i < ROW_COUNT; ++i) {
            int ry = y() + rowY(i);
            int editRow = (editing == 0) ? ROW_MEM
                        : (editing == 1) ? ROW_THREAD
                        : (editing == 2) ? ROW_JVM
                        : (editing == 3) ? ROW_GAMEARG
                        : -1;
            bool isEdit = (editing >= 0 && i == editRow);

            // ① 先画背景高亮（在文字之上会盖住字，所以必须最先画）
            int hx = x() + 24;
            int hw = LABEL_W + 20 + fw;          // 只覆盖「标签 + 输入框」，不含右侧提示
            bool rowHot = inRect(hx, ry, hw, 34, Fl::event_x(), Fl::event_y());
            if (rowHot && !isEdit) {
                fill_round_rect(hx - 6, ry - 2, hw + 12, 38, 8, clr_card_sel());
            }
            fill_round_rect(fx, ry, fw, 34, 6,
                            isEdit ? clr_accent2() : (rowHot ? clr_card_sel() : clr_inputbg()));

            // ② 再画标签文字（在高亮之上）
            draw_text(x() + 30, ry, LABEL_W, 34, labels[i],
                      (rowHot || isEdit) ? clr_text() : clr_dim(), 14);

            std::string val;
            Fl_Color vc = clr_text();
            std::string jvArg;
            int jvW = 0;

            if (isEdit) {
                val = editBuf;
                val += "_";   // 光标
            } else {
                switch (i) {
                    case ROW_DIR:    val = g_cfg.gameDir; break;
                    case ROW_JAVA:
                        val = g_cfg.javaPath;
                        jvArg = javaVerText();
                        break;
                    case ROW_MEM:    val = std::to_string(g_cfg.maxMemMB) + " MB"; break;
                    case ROW_THREAD: val = ""; break;   // 滑条行，不画文字值
                    case ROW_SRC:    val = kSourceOpts[g_cfg.dlSource]; break;
                    case ROW_WIN:    val = kWinOpts[g_cfg.winMode]; break;
                    case ROW_ISO:    val = kIsoOpts[g_cfg.isoMode]; break;
                    case ROW_JVM:     val = g_cfg.extraJvm.empty() ? "（未设置）" : g_cfg.extraJvm; break;
                    case ROW_GAMEARG: val = g_cfg.extraGame.empty() ? "（未设置）" : g_cfg.extraGame; break;
                }
            }

            int valW = fw - ARROW_W - 16;
            if (valW < 60) valW = 60;

            std::string shown = val;
            if (i == ROW_JAVA && !isEdit && !val.empty()) {
                size_t sp = val.find_last_of("\\/");
                if (sp != std::string::npos) {
                    std::string dir = val.substr(0, sp);
                    size_t sp2 = dir.find_last_of("\\/");
                    if (sp2 != std::string::npos)
                        shown = "…\\" + dir.substr(sp2 + 1) + "\\" + val.substr(sp + 1);
                }
            }
            draw_text(fx + 10, ry, valW, 34, shown, vc, 13);

            if (!jvArg.empty()) {
                // Java 版本号画在字段框外右侧（不压箭头）
                draw_text(fx + fw + 12, ry, 120, 34, "Java " + jvArg, clr_ok(), 12);
            }

            // 内存 / 线程行不画箭头（这两行是手动输入，没有下拉）
            // 只有下拉行画箭头（内存/线程/文本参数/authlib 行不画）
            bool hasArrow = (i == ROW_DIR || i == ROW_JAVA || i == ROW_SRC ||
                             i == ROW_WIN || i == ROW_ISO);
            if (hasArrow) {
                int ax = fx + fw - ARROW_W - 4;
                bool hotA = inRect(ax, ry + 2, ARROW_W, 30, Fl::event_x(), Fl::event_y());
                fill_round_rect(ax, ry + 2, ARROW_W, 30, 5, hotA ? clr_card_sel() : clr_card());
                arrowDown(ax + ARROW_W / 2, ry + 17, hotA ? clr_text() : clr_dim());
            }
            // ---------- 下载线程：滑动条 ----------
            if (i == ROW_THREAD) drawSlider(fx, ry, fw);

        }   // for ROW_COUNT
        fl_pop_clip();   // 结束行区域裁剪
        {
            int ry = y() + rowY(ROW_MEM);
            int rec = recommendedMem();
            long long ram = totalRamMB();
            // 推荐值提示
            std::string tip = "推荐 " + std::to_string(rec) + " MB（本机 " +
                              std::to_string(ram / 1024) + " GB）";
            // 提示文字放在按钮右侧，避免和按钮重叠
            draw_text(fx + fw + 102, ry + 5, 200, 24, tip, clr_dim(), 10);
            // 一键设为推荐
            int rb = fx + fw + 12;
            int rby = ry + 5;
            bool hotR = inRect(rb, rby, 84, 24, Fl::event_x(), Fl::event_y());
            fill_round_rect(rb, rby, 84, 24, 6, hotR ? clr_accent() : clr_card_sel());
            draw_text_center(rb, rby, 84, 24, "使用推荐", hotR ? FL_WHITE : clr_ok(), 11);
        }
        // 线程行提示：点一下可手动输入
        {
            int ry = y() + rowY(ROW_THREAD);
            draw_text(fx + fw + 12, ry, 200, 34, "点一下可手动输入", clr_dim(), 10);
        }

        // 底部按钮
        int by = y() + h() - 64;
        drawBtn(x() + 30,  by, 130, 40, "自动检测", false);
        drawBtn(x() + 176, by, 130, 40, "保存",     true);
        drawBtn(x() + 322, by, 110, 40, "关于",     false);

        if (!g_status.empty())
            draw_text(x() + 456, by, w() - 480, 40, g_status, clr_dim(), 12);
        drawDropdown();
        drawPageScrollbar();
        PageBase::draw();
        drawFadeOverlay();   // 切换淡入
    }

    void drawBtn(int bx, int by, int bw, int bh, const char* label, bool accent) {
        bool hot = inRect(bx, by, bw, bh, Fl::event_x(), Fl::event_y());
        fill_round_rect(bx, by, bw, bh, 8,
                        accent ? (hot ? clr_accent() : clr_accent2())
                               : (hot ? clr_card_sel() : clr_card()));
        draw_text_center(bx, by, bw, bh, label, accent ? FL_WHITE : clr_text(), 14);
    }

    static void arrowDown(int cx, int cy, Fl_Color c) {
        fl_color(c);
        fl_begin_polygon();
        fl_vertex(cx - 5, cy - 3);
        fl_vertex(cx + 5, cy - 3);
        fl_vertex(cx,     cy + 4);
        fl_end_polygon();
    }

    /// 下载线程滑条
    static const int SL_MIN = 1;
    static const int SL_MAX = 256;

    void sliderTrack(int fx, int fw, int& x0, int& x1) {
        x0 = fx + 10;
        x1 = fx + fw - 100;      // 右侧留出数字
        if (x1 < x0 + 40) x1 = x0 + 40;
    }

    static void drawCircleC(int cx, int cy, int r, Fl_Color c) {
        fl_color(c);
        fl_pie(cx - r, cy - r, r * 2, r * 2, 0, 360);
    }

    void drawSlider(int fx, int ry, int fw) {
        int x0, x1;
        sliderTrack(fx, fw, x0, x1);
        int cy = ry + 17;

        fill_round_rect(x0, cy - 3, x1 - x0, 6, 3, clr_card());

        int v = g_cfg.dlThreads;
        if (v < SL_MIN) v = SL_MIN;
        if (v > SL_MAX) v = SL_MAX;
        float t = (float)(v - SL_MIN) / (float)(SL_MAX - SL_MIN);
        int px = x0 + (int)((x1 - x0) * t + 0.5f);
        if (px > x0) fill_round_rect(x0, cy - 3, px - x0, 6, 3, clr_accent2());

        bool hot = inRect(px - 9, cy - 9, 18, 18, Fl::event_x(), Fl::event_y());
        drawCircleC(px, cy, 9, hot ? clr_accent() : clr_accent2());
        drawCircleC(px, cy, 5, clr_bg());

        // 数值区（可点击输入）
        int numX = x1 + 6, numW = 90;
        bool numHot = inRect(numX, ry, numW, 34, Fl::event_x(), Fl::event_y()) ||
                      (editing == 1 && inRect(numX, ry, numW, 34, Fl::event_x(), Fl::event_y()));
        if (editing == 1) {
            // 编辑中：画输入框
            fill_round_rect(numX, ry + 2, numW, 30, 6, clr_card_sel());
            draw_text(numX + 6, ry + 2, numW - 12, 30,
                      editBuf.c_str(),
                      clr_text(), 12);
        } else {
            if (numHot) fill_round_rect(numX, ry + 2, numW, 30, 6, clr_card());
        draw_text_right(x1 + 6, ry, 90, 34,
                        std::to_string(g_cfg.dlThreads) + " 线程", clr_text(), 12);
            draw_text(numX + numW - 12, ry + 8, 16, 16, "+", clr_dim(), 11);
        }
    }

    void sliderFromX(int mx, int fx, int fw) {
        int x0, x1;
        sliderTrack(fx, fw, x0, x1);
        if (mx < x0) mx = x0;
        if (mx > x1) mx = x1;
        float t = (float)(mx - x0) / (float)(x1 - x0);
        int v = SL_MIN + (int)(t * (SL_MAX - SL_MIN) + 0.5f);
        if (v < SL_MIN) v = SL_MIN;
        if (v > SL_MAX) v = SL_MAX;
        g_cfg.dlThreads = v;
        SaveConfig();
        redraw();
    }

    // 「使用推荐」按钮统一坐标（draw 和 handle 共用，窗口拉伸也不会点不到）
    void recBtnRect(int& bx, int& by, int& bw, int& bh) const {
        int fx, fw;
        fieldRect(fx, fw);
        bx = fx + fw + 12;
        by = y() + rowY(ROW_MEM) + 2;
        bw = 150;
        bh = 30;
    }

    void dropGeom(int& fx, int& fw, int& ry, int& mh, int& visible) {
        fieldRect(fx, fw);
        int n = dropCount();
        ry = y() + rowY(openDrop) + 37;
        const int ih = 28;
        visible = n > 8 ? 8 : n;
        if (visible < 1) visible = 1;
        mh = visible * ih + 8;
        if (ry + mh > y() + h() - 70) ry = y() + h() - 70 - mh;
        if (ry < y() + 60) ry = y() + 60;
    }

    void drawDropdown() {
        if (openDrop < 0) return;

        int fx, fw, ry, mh, visible;
        dropGeom(fx, fw, ry, mh, visible);
        int n = dropCount();
        const int ih = 28;

        fill_round_rect(fx, ry, fw, mh, 8, clr_card_sel());
        stroke_round_rect(fx, ry, fw, mh, 8, clr_accent());

        if (n == 0) {
            draw_text(fx + 12, ry + 4, fw - 24, ih, "（没有检测到候选）", clr_dim(), 12);
            return;
        }

        for (int k = 0; k < visible; ++k) {
            int i = k + dropScroll;
            if (i >= n) break;
            int iy = ry + 4 + k * ih;

            std::string txt, sub;
            bool cur = false;
            switch (openDrop) {
                case ROW_DIR:  txt = dirCands[i].path; sub = dirCands[i].label;
                               cur = (dirCands[i].path == g_cfg.gameDir); break;
                case ROW_JAVA: txt = javaCands[i].path; sub = javaCands[i].label;
                               cur = (javaCands[i].path == g_cfg.javaPath); break;
                case ROW_SRC:  txt = kSourceOpts[i]; cur = (g_cfg.dlSource == i); break;
                case ROW_WIN:  txt = kWinOpts[i];    cur = (g_cfg.winMode == i); break;
                case ROW_ISO:  txt = kIsoOpts[i];    cur = (g_cfg.isoMode == i); break;
            }

            bool hot = inRect(fx + 2, iy, fw - 4, ih - 2, Fl::event_x(), Fl::event_y());
            if (hot)        fill_round_rect(fx + 2, iy, fw - 4, ih - 2, 5, clr_accent2());
            else if (cur) {
                fill_round_rect(fx + 2, iy, fw - 4, ih - 2, 5, clr_accent2());  // 选中项：强调色底
                fill_round_rect(fx + 2, iy + 5, 3, ih - 12, 0, FL_WHITE);      // 左侧白条
            }

            Fl_Color tc = (hot || cur) ? FL_WHITE : clr_text();

            if (!sub.empty()) {
                if (cur) draw_text(fx + 14, iy, 96, ih - 2, sub, FL_WHITE, 11);
                else     draw_text(fx + 12, iy, 96, ih - 2, sub, hot ? FL_WHITE : clr_ok(), 11);
                draw_text(fx + 112, iy, fw - 124, ih - 2, txt, tc, (cur || hot) ? 13 : 12);
            } else {
                draw_text(fx + 12, iy, fw - 30, ih - 2, txt, tc, (cur || hot) ? 13 : 12);
                if (cur) draw_text_right(fx, iy, fw - 12, ih - 2, "✓", FL_WHITE, 13);
            }
        }

        if (n > visible) {
            draw_text_right(fx, ry + mh - 14, fw - 10, 14,
                            std::to_string(dropScroll + 1) + "-" +
                            std::to_string(std::min(n, dropScroll + visible)) +
                            "/" + std::to_string(n), clr_dim(), 10);
        }
    }

    // ============ 事件 ============
    int handle(int e) override {
        // ===== 通用滚动：滚动条拖动 + 滚轮 =====
        if (handlePageBar(e, Fl::event_x(), Fl::event_y())) return 1;
        if (handlePageWheel(e, Fl::event_dy())) return 1;
        int mx = Fl::event_x(), my = Fl::event_y();
        int fx, fw;
        fieldRect(fx, fw);

        if (draggingSlider) {
            if (e == FL_DRAG || e == FL_MOVE) {
                sliderFromX(mx, fx, fw);
                return 1;
            }
            if (e == FL_RELEASE) {
                draggingSlider = false;
                SaveConfig();
                redraw();
                return 1;
            }
            // 新的 FL_PUSH 说明上一轮拖动已结束（可能丢了 RELEASE），清掉残留状态
            if (e == FL_PUSH) { draggingSlider = false; }
        }

        // ---------- 数字输入中 ----------
        if (editing >= 0) {
            if (e == FL_KEYBOARD || e == FL_KEYUP) {
                int k = Fl::event_key();
                if (k == FL_Enter || k == FL_KP_Enter) { commitEdit(); return 1; }
                if (k == FL_Escape) { editing = -1; editBuf.clear(); redraw(); return 1; }
                if (k == FL_BackSpace) {
                    if (!editBuf.empty()) editBuf.pop_back();
                    redraw(); return 1;
                }
                if (k == FL_Delete) { editBuf.clear(); redraw(); return 1; }
                const char* t = Fl::event_text();
                if (t && *t) {
                    for (const char* p = t; *p; ++p) {
                        // 数字字段只收数字；文本参数收任意可打印字符
                        if (editing >= 2) {
                            if (*p >= 0x20 && *p < 0x7F && editBuf.size() < 200) editBuf += *p;
                        } else {
                            if (*p >= '0' && *p <= '9' && editBuf.size() < 6) editBuf += *p;
                        }
                    }
                    redraw();
                }
                return 1;
            }
            if (e == FL_UNFOCUS) { commitEdit(); return 1; }
            if (e == FL_PUSH) {
                // ★ 按 editing 映射到真实行（2=JVM 3=游戏参数，其余按内存行）
                int editRow = (editing == 2) ? ROW_JVM
                            : (editing == 3) ? ROW_GAMEARG
                            : ROW_MEM;
                int ry = y() + rowY(editRow);
                // 只认整行，点到行外就提交
                if (!inRect(x() + 30, ry, w() - 54, 34, mx, my)) { commitEdit(); }
                else return 1;
            }
            if (e == FL_MOVE || e == FL_ENTER || e == FL_LEAVE) return 1;
            return 1;
        }

        // ---------- 下拉展开中 ----------
        if (openDrop >= 0) {
            int fx2, fw2, ry, mh, visible;
            dropGeom(fx2, fw2, ry, mh, visible);
            int n = dropCount();
            const int ih = 28;

            if (e == FL_MOUSEWHEEL) {
                dropScroll += Fl::event_dy();   // FLTK: 向下滚 dy>0
                int maxS = n - visible;
                if (maxS < 0) maxS = 0;
                if (dropScroll < 0) dropScroll = 0;
                if (dropScroll > maxS) dropScroll = maxS;
                redraw();
                return 1;
            }
            if (e == FL_PUSH && Fl::event_button() == FL_LEFT_MOUSE) {
                if (mx >= fx2 && mx < fx2 + fw2 && my >= ry && my < ry + mh) {
                    int k = (my - ry - 4) / ih;
                    int i = k + dropScroll;
                    if (i >= 0 && i < n) pickDrop(i);
                    redraw();
                    return 1;
                }
                // 点到下拉以外 → 关闭
                openDrop = -1;
                dropScroll = 0;
                redraw();
                return 1;
            }
            // 展开中其它事件一律吞掉，绝不让 FL_MOVE 掉到下面的行点击逻辑
            return 1;
        }

        // ============================================================
        //  只有 FL_PUSH 才允许改 openDrop / editing / draggingSlider
        //  鼠标移动类事件只负责触发重绘（hover 高亮），不改任何状态
        // ============================================================
        if (e != FL_PUSH || Fl::event_button() != FL_LEFT_MOUSE) {
            if (e == FL_MOVE || e == FL_ENTER || e == FL_LEAVE || e == FL_DRAG) {
                redraw();     // 让 inRect(..Fl::event_x()) 重新算 hover
                return 1;
            }
            return PageBase::handle(e);
        }

        // ---------- 整行可点（内存/线程行除外，它们是字段内）----------
        {
            int rowX = x() + 30;
            int rowW = x() + w() - 24 - rowX;
            if (rowW < 100) rowW = 100;

            for (int i = 0; i < ROW_COUNT; ++i) {
                int ry = y() + rowY(i);
                // 行在可视区外就跳过（滚动后）
                if (ry + 34 < y() + 66 || ry > y() + h() - 76) continue;

                if (i == ROW_THREAD) {
                    // 先判断是否点在数值区（可输入）
                    int x0, x1;
                    sliderTrack(fx, fw, x0, x1);
                    int numX = x1 + 6, numW = 90;
                    if (inRect(numX, ry, numW, 34, mx, my)) {
                        editing = 1;
                        editBuf = std::to_string(g_cfg.dlThreads);
                        if (Fl::focus() != this) Fl::focus(this);
                        redraw();
                        return 1;
                    }
                    // 线程行：只认字段框（滑条区域），避免误触
                    if (!inRect(fx, ry, fw, 34, mx, my)) continue;
                    draggingSlider = true;
                    sliderFromX(mx, fx, fw);
                    return 1;
                }
                if (i == ROW_MEM) {
                    if (!inRect(fx, ry, fw, 34, mx, my)) continue;
                    editing = 0;
                    editBuf = std::to_string(g_cfg.maxMemMB);
                    take_focus();
                    if (Fl::focus() != this) Fl::focus(this);
                    redraw();
                    return 1;
                }

                // 额外参数行：点字段框进入文本编辑
                if (i == ROW_JVM || i == ROW_GAMEARG) {
                    if (!inRect(fx, ry, fw, 34, mx, my)) continue;
                    editing = (i == ROW_JVM) ? 2 : 3;
                    editBuf = (i == ROW_JVM) ? g_cfg.extraJvm : g_cfg.extraGame;
                    if (Fl::focus() != this) Fl::focus(this);
                    redraw();
                    return 1;
                }


                // 其余行：整行可点（下拉）
                if (!inRect(rowX, ry, rowW, 34, mx, my)) continue;

                // ★ 点「游戏目录」行不再同步 RefreshDirCands()：
                //   它会探测 C:/D:/E: 上的多个候选目录，一旦某个盘在睡眠或
                //   是慢速设备，is_directory 会阻塞十几秒，整窗直接「未响应」。
                //   改成后台扫描，先用已有缓存把下拉展开。
                if (i == ROW_DIR && dirCands.empty()) {
                    dirCands = g_dirCands;
                    if (!g_dirCandWorker.exchange(true)) {
                        std::thread([]() {
                            try { std::locale::classic(); } catch (...) {}
                            RefreshDirCands();
                            g_dirCandWorker = false;
                        }).detach();
                    }
                    if (dirCands.empty()) SetStatus(L"正在查找游戏目录…");
                }
                // ★ 同理：Java 探测要扫 Program Files\Java 等目录
                if (i == ROW_JAVA && javaCands.empty()) {
                    javaCands = g_javaCands;
                    if (javaCands.empty()) {
                        if (!g_javaCandWorker.exchange(true)) {
                            std::thread([]() {
                                try { std::locale::classic(); } catch (...) {}
                                RefreshJavaCands();
                                g_javaCandWorker = false;
                            }).detach();
                        }
                        SetStatus(L"正在查找 Java…");
                    }
                }
                openDrop = i;
                dropScroll = 0;
                redraw();
                return 1;
            }
        }

        // ---------- 底部按钮（同样只能 FL_PUSH 触发）----------
        int by = y() + h() - 64;
        if (inRect(x() + 30, by, 130, 40, mx, my)) {
            // ★ 「自动检测游戏目录」原来在点击回调里同步探测 5 个候选目录
            //   （D:/MC、D:/.minecraft 等），慢盘一卡整窗就假死。
            //   改成后台探测，结果用 Fl::awake 回到 UI 线程。
            static std::atomic<bool> detectWorker{ false };
            if (detectWorker.exchange(true)) return 1;
            SetStatus(L"正在检测游戏目录…");
            redraw();
            std::thread([]() {
                try { std::locale::classic(); } catch (...) {}
                std::string d = DetectGameDir();
                struct R { std::string dir; };
                auto* r = new R{ d };
                Fl::awake([](void* u) {
                    R* rr = (R*)u;
                    std::string d = rr->dir;
                    delete rr;
                    if (d.empty()) SetStatus(L"没有找到 .minecraft 目录");
                    else {
                        SetGameDir(d);
                        SetStatus(L"已检测到游戏目录");
                    }
                    if (PageSettings::active) PageSettings::active->redraw();
                    if (g_win) g_win->redraw();
                });
            }).detach();
            return 1;
        }
        if (inRect(x() + 176, by, 130, 40, mx, my)) {
            SaveConfig();
            SetStatus(L"设置已保存");
            redraw();
            return 1;
        }
        {
            int rb, rby, rbw, rbh;
            recBtnRect(rb, rby, rbw, rbh);
            if (inRect(rb, rby, rbw, rbh, mx, my)) {
                int rec = recommendedMem();
                g_cfg.maxMemMB = rec;
                SaveConfig();
                SetStatus(L"已设为推荐内存 " + std::to_wstring(rec) + L" MB");
                redraw();
                return 1;
            }
        }
        if (inRect(x() + 322, by, 110, 40, mx, my)) {
            showAbout();
            return 1;
        }
        return 1;
    }
    void commitEdit() {
        if (editing < 0) return;

        if (editing == 2) {              // 额外 JVM 参数（字符串）
            g_cfg.extraJvm = editBuf;
            SetStatus(L"额外 JVM 参数已保存");
        } else if (editing == 3) {       // 额外游戏参数
            g_cfg.extraGame = editBuf;
            SetStatus(L"额外游戏参数已保存");
        } else if (editing == 4) {       // CF 中转站
            if (!editBuf.empty()) g_cfg.cfProxy = editBuf;
            SetStatus(L"CurseForge 中转站已保存");
        } else {
            int v = editBuf.empty() ? 0 : std::atoi(editBuf.c_str());
            if (editing == 0) {
                if (v > 0) g_cfg.maxMemMB = v;
            } else {
                if (v >= 1 && v <= 256) g_cfg.dlThreads = v;
                else if (v < 1) g_cfg.dlThreads = 1;
                else g_cfg.dlThreads = 256;
            }
        }
        SaveConfig();
        editing = -1;
        editBuf.clear();
        redraw();
    }

    void pickDrop(int i) {
        switch (openDrop) {
            case ROW_DIR:
                if (i < (int)dirCands.size()) {
                    SetGameDir(dirCands[i].path);
                    jvFor_.clear();
                    SetStatus(L"游戏目录已切换");
                }
                break;
            case ROW_JAVA:
                if (i < (int)javaCands.size()) {
                    g_cfg.javaPath = javaCands[i].path;
                    jvFor_.clear();
                    SaveConfig();
                    SetStatus(L"Java 已切换");
                }
                break;
            case ROW_SRC:
                g_cfg.dlSource = i;
                SaveConfig();
                SetStatus(std::wstring(L"下载源：") + U8ToW(kSourceOpts[i]));
                break;
            case ROW_WIN:
                g_cfg.winMode = i;
                SaveConfig();
                SetStatus(std::wstring(L"窗口模式：") + U8ToW(kWinOpts[i]));
                break;
            case ROW_ISO:
                g_cfg.isoMode = i;
                SaveConfig();
                SetStatus(std::wstring(L"版本隔离：") + U8ToW(kIsoOpts[i]));
                break;
        }
        openDrop = -1;
        dropScroll = 0;
        redraw();
    }
};

const char* PageSettings::kSourceOpts[3] = { "自动", "仅官方", "仅 BMCLAPI" };
const char* PageSettings::kWinOpts[3]    = { "窗口", "最大化", "全屏" };
const char* PageSettings::kIsoOpts[3]    = { "隔离所有实例", "仅模组实例", "不隔离" };
PageSettings* PageSettings::active = nullptr;

// ============================ 关于页 ============================
class PageAbout : public PageBase {
public:
    RoundButton* btnBack  = nullptr;
    RoundButton* btnCheck = nullptr;

    PageAbout(int W, int H) : PageBase(W, H) {
        btnBack = new RoundButton(0, 0, 120, 40, "返回设置");
        btnBack->callback([](Fl_Widget*, void*) { backFromAbout(); });
        addTo(this, btnBack, 30, H - 60);

        btnCheck = new RoundButton(0, 0, 130, 40, "检查更新");
        btnCheck->callback([](Fl_Widget*, void* d) {
            auto* self = (PageAbout*)d;
            // 已有新版本 → 直接下载；否则先检查
            if (g_updateState.load() == 2 && !g_newUrl.empty()) {
                SetStatus(L"正在下载新版本…");
                self->redraw();
                std::thread([]() { StartUpdate(); }).detach();
                return;
            }
            if (g_updateState.load() == 1) return;      // 正在检查
            g_updateState = 1;
            SetStatus(L"正在检查更新…");
            self->redraw();
            std::thread([]() { UpdateThread(true); }).detach();
        }, this);
        addTo(this, btnCheck, W - 170, H - 60);
        end();
    }

    void resize(int X, int Y, int W, int H) override {
        PageBase::resize(X, Y, W, H);
        if (btnBack)  btnBack->resize(X + 30, Y + H - 60, 120, 40);
        if (btnCheck) btnCheck->resize(X + W - 170, Y + H - 60, 130, 40);
    }

    // 链接区域（用于点击判定）
    void linkRect(int& lx, int& ly, int& lw, int& lh) const {
        lx = x() + 40;
        // 布局固定：130(首行) + 3行×34 = 232 → 说明文字 232+14/232+38 → 链接 396
        ly = y() + 396;
        lw = 420;
        lh = 26;
    }

    // 内容总高度（关于页内容较多，窗口矮时要能滚）
    int contentHeight() override { return 560; }   // 实测内容约 550

    void draw() override {
        fill_round_rect(x(), y(), w(), h(), 0, clr_bg());
        drawScrollBegin();   // 裁剪 + 按 pageScroll 平移

        int cx = x() + 40, cy = y() + 30;
        // ★ 应用图标（资源 100）
        auto appIcon = GetAppIconImage(72);
        if (appIcon) appIcon->draw(cx, cy, 72, 72);
        else fill_round_rect(cx, cy, 72, 72, 14, clr_accent2());
        draw_text(cx + 90, cy + 2, 480, 34, "ReignLaunch", clr_text(), 22);
        draw_text(cx + 90, cy + 40, 480, 24, "Reign Launch", clr_dim(), 14);

        // ---------- 基本信息 ----------
        int ly = y() + 130;
        struct KV { const char* k; std::string v; };
        KV rows[] = {
            { "版本",     APP_VER_STR },
            { "制作人",   "加纳GanarilMyrth（抖音）" },
            { "游戏目录", g_cfg.gameDir },
        };
        for (auto& r : rows) {
            draw_text(cx, ly, 100, 26, r.k, clr_dim(), 13);
            draw_text(cx + 110, ly, w() - 200, 26, r.v, clr_text(), 13);
            ly += 34;
        }

        draw_text(cx, ly + 14, w() - 120, 22, "从零自制的 Minecraft 启动器。", clr_dim(), 12);
        draw_text(cx, ly + 38, w() - 120, 22, "支持多账户、加载器安装、Java 自动匹配。", clr_dim(), 12);

        // ---------- 开源地址（可点击） ----------
        int lx, lkY, lw, lh;
        linkRect(lx, lkY, lw, lh);
        draw_text(cx, lkY - 30, 200, 22, "开源地址", clr_dim(), 12);

        bool hotLink = inRect(lx, lkY, lw, lh, Fl::event_x(), Fl::event_y());
        draw_text(lx, lkY, lw, lh,
                  "https://github.com/ShadowForgekin/ReignLaunch",
                  hotLink ? clr_accent() : clr_accent2(), 13);
        if (hotLink) {
            // 悬停时画下划线
            fl_color(clr_accent());
            fl_line(lx, lkY + 22, lx + 340, lkY + 22);
        }

        // ---------- 特别鸣谢 ----------
        int ty = lkY + 42;
        draw_text(cx, ty, 200, 22, "特别鸣谢", clr_dim(), 12);
        draw_text(cx, ty + 24, w() - 80, 20,
                  "Powered by FLTK 1.4.5 · miniz 3.1.2 · nlohmann/json 3.12.0",
                  clr_dim(), 11);
        draw_text(cx, ty + 48, w() - 80, 20,
                  "数据源 MCIM · BMCLAPI · Modrinth · CurseForge",
                  clr_dim(), 11);

        // ---------- 更新状态 ----------
        {
            int st = g_updateState.load();
            std::string msg;
            Fl_Color mc = clr_dim();
            switch (st) {
                case 1: msg = "正在检查更新…"; break;
                case 2:
                    msg = "发现新版本 " + WToU8(g_newTag) + "，点「检查更新」下载";
                    mc = clr_ok();
                    break;
                case 3: msg = std::string("已是最新版本 (") + APP_VER_STR + ")"; mc = clr_ok(); break;
                case 4: msg = "检查失败（网络问题或未发布 Release）"; mc = clr_err(); break;
                default: break;
            }
            if (!msg.empty())
                draw_text(cx, y() + h() - 96, w() - 240, 24, msg, mc, 12);
        }

        if (!g_status.empty())
            draw_text(cx, y() + h() - 36, w() - 200, 22, g_status, clr_dim(), 12);

        drawScrollEnd();
        PageBase::draw();
        drawPageScrollbar();
        drawFadeOverlay();   // 切换淡入
    }

    int handle(int e) override {
        // ===== 通用滚动：滚动条拖动 + 滚轮 =====
        if (handlePageBar(e, Fl::event_x(), Fl::event_y())) return 1;
        if (handlePageWheel(e, Fl::event_dy())) return 1;
        // 先给子控件（按钮）
        if (e == FL_PUSH || e == FL_RELEASE || e == FL_MOVE || e == FL_ENTER || e == FL_LEAVE) {
            if (PageBase::handle(e)) return 1;
        }


        int mx = Fl::event_x(), my = Fl::event_y() + pageScroll;   // 换算成内容坐标

        if (e == FL_PUSH && Fl::event_button() == FL_LEFT_MOUSE) {
            int lx, ly, lw, lh;
            linkRect(lx, ly, lw, lh);
            if (inRect(lx, ly, lw, lh, mx, my)) {
                // 打开 GitHub 页面
                ShellExecuteW(nullptr, L"open",
                              L"https://github.com/ShadowForgekin/ReignLaunch",
                              nullptr, nullptr, SW_SHOWNORMAL);
                SetStatus(L"已在浏览器中打开项目主页");
                redraw();
                return 1;
            }
            return 1;
        }

        if (e == FL_MOVE) {
            // 输入框上时不截获，让 FLTK 管光标
            Fl_Widget* hw = Fl::belowmouse();
            if (hw && dynamic_cast<Fl_Input*>(hw)) return 0;
            redraw(); return 1;
        }
        if (e == FL_ENTER || e == FL_LEAVE) { redraw(); return 1; }
        return PageBase::handle(e);
    }

    static bool inRect(int rx, int ry, int rw, int rh, int mx, int my) {
        return mx >= rx && mx < rx + rw && my >= ry && my < ry + rh;
    }
};

// ============================ 主窗口 ============================
static PageDownload* pageDownload = nullptr;
static PageInstance* pageInstance = nullptr;
static PageUser*     pageUser     = nullptr;
static PageSettings* pageSettings = nullptr;

// ============================ 自适应布局 ============================
// 窗口最大化/拉伸时，把所有页面、浮层、标题栏都重新铺满
static Fl_Box*    g_headerBg = nullptr;
static const int  HDR_H = 66;
Fl_Widget* g_tabBtn[8] = { nullptr };
int        g_tabCount = 0;
CaptionBtn* g_btnMin   = nullptr;
DownloadPill* g_dlPill = nullptr;
CaptionBtn* g_btnClose = nullptr;

static void layoutAll(int W, int H) {
    if (W < 800) W = 800;
    if (H < 500) H = 500;
    if (g_headerBg) g_headerBg->resize(0, 0, W, HDR_H);

    // 顶部标签按钮跟着重排（标签固定宽 86，间距 6，从 x=220 开始）
    for (int t = 0; t < g_tabCount; ++t) {
        if (!g_tabBtn[t]) continue;
        g_tabBtn[t]->resize(220 + t * 92, 17, 86, 32);
    }
    // 最小化 / 关闭（贴右上角）
    if (g_btnClose) g_btnClose->position(W - 46, 0);
    if (g_btnMin)   g_btnMin->position(W - 88, 0);
    if (g_dlPill) g_dlPill->position(W - 244, 0);

    int CH = H - HDR_H;
    if (CH < 100) CH = 100;

    for (int i = 0; i < P_COUNT; ++i) {
        if (!g_pages[i]) continue;
        g_pages[i]->resize(0, HDR_H, W, CH);   // 虚函数，触发各页自己的重排
    }
    if (g_aboutPage) g_aboutPage->resize(0, HDR_H, W, CH);
    if (g_overlay)   g_overlay->resize(0, HDR_H, W, CH);
    if (g_win)       g_win->redraw();
}

// 自定义窗口：resize 时重新布局
class MainWindow : public Fl_Double_Window {
public:
    MainWindow(int W, int H, const char* t) : Fl_Double_Window(W, H, t) {}
    void resize(int X, int Y, int W, int H) override {
        Fl_Double_Window::resize(X, Y, W, H);
        layoutAll(W, H);
    }
};

// ============================ 全局事件过滤器 ============================
// FLTK 的 Fl_Group 会先把事件分派给子控件，
// 启动页左侧导航栏没有对应子控件，所以要在这里拦截。
static PageLaunch* g_pageLaunchPtr = nullptr;

static int global_handler(int e) {
    // ★ 递归保护：这里直接调 pageLaunch->handle()，
    //   而 PageLaunch::handle() 最后会落到 PageBase::handle() → Fl_Group::handle()。
    //   如果某条路径又把事件送回 Fl::handle_ / 全局 handler，就会无限递归。
    //   用一个「正在转发」标志把重入切断，保证任何情况下都只转发一层。
    static bool forwarding = false;
    if (forwarding) return 0;

    if (g_pageLaunchPtr && (e == FL_PUSH || e == FL_RELEASE || e == FL_MOVE)) {
        Fl_Widget* pw = Fl::belowmouse();
        // 只有当鼠标在启动页区域、且没被其它控件处理时才转给启动页
        if (g_curPage == P_LAUNCH && pw == (Fl_Widget*)g_pageLaunchPtr) {
            forwarding = true;
            int r = g_pageLaunchPtr->handle(e);
            forwarding = false;
            if (r) return 1;
        }
    }
    if (g_pageLaunchPtr && e == FL_PUSH) {
        int mx = Fl::event_x(), my = Fl::event_y();
        if (g_curPage == P_LAUNCH &&
            mx >= g_pageLaunchPtr->x() && mx < g_pageLaunchPtr->x() + LP_SIDEBAR) {
            forwarding = true;
            int r = g_pageLaunchPtr->handle(e);
            forwarding = false;
            if (r) return 1;
        }
    }
    return 0;
}

static bool g_rebuildPending = false;
static void ui_tick(void*) {
    // ★ 下载任务面板：由 UI 定时器统一驱动（按数据变化决定是否重绘）
    if ((g_taskActive.load() || g_launching.load()) && pageDownload && g_curPage == P_DOWNLOAD) {
        static long long  lastGot = -1, lastTot = -1;
        static int        lastDoneCnt = -1;
        static int        lastTaskCnt = -1;
        static ULONGLONG  lastStamp = 0;
        long long gg = g_taskBytesGot.load(), tt = g_taskBytesTotal.load();
        int dc = g_taskDoneCnt.load(), tc = g_taskTotalCnt.load();
        ULONGLONG nowT = GetTickCount64();
        bool changed = (gg != lastGot || tt != lastTot || dc != lastDoneCnt || tc != lastTaskCnt);
        // 速度是浮点数，字节不变也要刷新（150ms 一次，实时感）
        if (changed || nowT - lastStamp >= 150) {
            lastGot = gg; lastTot = tt; lastDoneCnt = dc; lastTaskCnt = tc;
            lastStamp = nowT;
            pageDownload->damage(FL_DAMAGE_ALL);
            if (g_dlPill) g_dlPill->redraw();
        } else if (g_launching.load()) {
            // 解析/创建目录阶段没有任务数据，也要刷新（显示「正在准备」）
            if (g_dlPill) g_dlPill->redraw();
            static ULONGLONG lastPrep = 0;
            if (nowT - lastPrep >= 200) { lastPrep = nowT; pageDownload->damage(FL_DAMAGE_ALL); }
        }
    }

    // ★ 账号列表变化 → 刷新用户页（登录后不刷新是老 bug）
    {
        static size_t lastAccCnt = (size_t)-1;
        static int    lastAccSel = -2;
        size_t ac = g_cfg.accounts.size();
        int as = g_cfg.activeAcc;
        if (ac != lastAccCnt || as != lastAccSel) {
            lastAccCnt = ac; lastAccSel = as;
            if (pageUser) { pageUser->refresh(); pageUser->redraw(); }
            if (pageLaunch) pageLaunch->redraw();
        }
    }

    // ★ 进度状态变化 → 立刻重绘启动页（否则「正在补全文件」会残留）
    {
        static int lastPst = -1;
        int pst = g_progState.load();
        if (pst != lastPst) {
            lastPst = pst;
            if (pageLaunch) pageLaunch->redraw();
        }
    }

    // ★ 浮层显示期间：只做浮层自己的事，跳过所有后台页面的重绘/巡检
    if (g_overlay && g_overlay->visible()) {
        ui_tickOverlayOnly();
        Fl::repeat_timeout(0.12, ui_tick, nullptr);
        return;
    }
    // ★ 后台扫描完成 → UI 线程刷新版本列表
    if (g_needScanVersions.exchange(false)) {
        if (pageLaunch) pageLaunch->refresh();
        if (g_curPage == P_LAUNCH && pageLaunch) pageLaunch->redraw();
        if (g_win) g_win->redraw();
        Log("[UI] 版本列表已更新（" + std::to_string(g_versions.size()) + " 个）");
    }
    // ★ 版本清单：状态/进度任何变化都重绘下载页
    {
        static int lastMcSt = -1, lastMcPct = -1;
        // 拉取进行中：每 tick 都重绘，保证百分比可见地跳动
        if (g_mcVersState.load() == 1 && g_curPage == P_DOWNLOAD && pageDownload)
            pageDownload->redraw();
        int mst = g_mcVersState.load(), mpc = g_mcVersProg.load();
        if (mst != lastMcSt || mpc != lastMcPct) {
            lastMcSt = mst;
            lastMcPct = mpc;
            if (g_curPage == P_DOWNLOAD && pageDownload) pageDownload->redraw();
        }
    }

    // ★ 模组列表/版本列表：状态或进度变化就重绘
    // 模组拉取中同样每 tick 重绘
    if ((g_modState.load() == 1 || g_modVerState.load() == 1) &&
        g_curPage == P_DOWNLOAD && pageDownload)
        pageDownload->redraw();
    static int lastModState = -1, lastModVerState = -1, lastModPct = -1;
    int ms = g_modState.load(), mvs = g_modVerState.load(), mp = g_modProg.load();
    if (ms != lastModState || mvs != lastModVerState || mp != lastModPct) {
        lastModState = ms;
        lastModVerState = mvs;
        lastModPct = mp;
        if (g_curPage == P_DOWNLOAD && pageDownload) pageDownload->redraw();
    }

    // ★ 更新检查完成后刷新关于页
    static int lastUpdState = -1;
    int us = g_updateState.load();
    if (us != lastUpdState) {
        lastUpdState = us;
        if (g_curPage == P_SETTINGS && g_aboutPage) g_aboutPage->redraw();
        if (us == 2) SetStatus(L"发现新版本 " + g_newTag + L"，点「检查更新」下载");
        else if (us == 3) SetStatus(L"已是最新版本");
        else if (us == 4) SetStatus(L"更新检查失败（网络问题）");
    }

    // ★ 头像后台加载：账号有变化但还没头像的，拉一次
    {
        static int lastAvCount = -1;
        int ac = (int)g_cfg.accounts.size();
        if (ac != lastAvCount) {
            lastAvCount = ac;
                if (!g_avatarFetching.exchange(true)) {
                std::thread([]() {
                    try { std::locale::classic(); } catch (...) {}
                    RefreshAllAvatars();
                    g_avatarFetching = false;
                    if (!g_appClosing.load() && g_curPage == P_USER && pageUser) pageUser->redraw();
                }).detach();
                }
            }
        }
    // ★ 模组图标有更新时刷新下载页
    {
        static unsigned int lastIconStamp = 0;
        unsigned int st = g_modIconStamp.load();
        if (st != lastIconStamp && g_curPage == P_DOWNLOAD && pageDownload) {
            lastIconStamp = st;
            pageDownload->redraw();
        }
    }

    // ★ 头像缓存有更新时刷新界面
    {
        // ★ 用「头像缓存版本号」判断（size 删了又加会相同，检测不到）
        // ★ 关键：stamp 的记录必须无条件更新。原来只有停在用户页才更新
        //   lastAvStamp，换皮肤时若正好不在用户页，切回来时 stamp 已被
        //   "消耗"，就再也不会重绘 —— 头像看起来永远不更新。
        static unsigned int lastAvStamp = 0;
        unsigned int stamp = g_avatarStamp.load();
        if (stamp != lastAvStamp) {
            lastAvStamp = stamp;
            if (g_curPage == P_USER && pageUser) {
                pageUser->refresh();
                pageUser->redraw();
            }
            if (pageLaunch) pageLaunch->redraw();   // 启动页也头像
            if (g_win) g_win->redraw();
        }
    }

    // ★ 账号列表巡检：后台登录/创建完成后自动刷新（不用切页面）
    {
        static int lastAccCount = -1;
        static int lastAccActive = -2;
        int ac = (int)g_cfg.accounts.size();
        int aa = g_cfg.activeAcc;
        if (ac != lastAccCount || aa != lastAccActive) {
            lastAccCount  = ac;
            lastAccActive = aa;
            if (g_curPage == P_USER && pageUser) {
                pageUser->refresh();
                pageUser->redraw();
            }
        }
    }

    // ★ 加载器版本后台结果保底巡检（draw 不触发时也能取到）
    // ★ 无条件取走后台结果（否则离开下载页后 ldrBusy 永远为 1）

    // ★ 把后台线程的步骤进度同步到启动浮层（进度条 + 步骤提示）
    static int  lastStep = -1;
    static bool lastLaunching = false;
    static int  finishedTick = 0;
    if (g_overlay && g_overlay->visible()) {
        int sc = g_stepCur.load();
        if (sc != lastStep) {
            lastStep = sc;
            g_overlay->setStep(sc);
        }

        // ★ 游戏异常退出 → 弹错误浮层（不要走「完成」逻辑）
        if (g_gameCrashed.exchange(false)) {
            std::string detail;
            { std::lock_guard<std::mutex> lk(g_crashMtx); detail = g_crashDetail; }
            g_overlay->showError("游戏启动失败", detail, g_gameExitCode.load());
                g_overlay->damage(FL_DAMAGE_ALL);   // 只标记自己
            lastLaunching = false;
            finishedTick = 0;
            g_progStep = 0;
            return;
        }

        // ★ 启动完成：游戏窗口已出现（g_launching 从 true 变 false）
        bool nowLaunching = g_launching;
        if (lastLaunching && !nowLaunching) {
            g_progStep = 4;
            SetOp("游戏已启动");
            g_overlay->setDone();
            finishedTick = 0;
        }
        if (!nowLaunching && g_progStep.load() >= 4) {
            ++finishedTick;
            if (finishedTick >= 24) {   // 50ms × 24 ≈ 1.2 秒后自动关闭
                if (g_overlay->onClose) g_overlay->onClose();
                finishedTick = 0;
                g_progStep = 0;
            }
        }
        lastLaunching = nowLaunching;
        // ★ 只在进度/步骤/操作文字变化时重绘（避免无脑 50ms 全屏重绘卡死）
        {
            static long long lastCurV = -1, lastTotV = -1;
            static int       lastStepV = -1;
            static size_t    lastOpLen = (size_t)-1;
            static int       lastDoneV = -1;
            long long cc = g_progCur.load(), tt = g_progTotal.load();
            int ss2 = g_progStep.load();
            int dd2 = g_overlay->isDone() ? 1 : 0;
            size_t ol;
            { std::lock_guard<std::mutex> lk(g_opMtx); ol = g_opText.size(); }
            if (cc != lastCurV || tt != lastTotV || ss2 != lastStepV ||
                ol != lastOpLen || dd2 != lastDoneV) {
                lastCurV = cc; lastTotV = tt; lastStepV = ss2;
                lastOpLen = ol; lastDoneV = dd2;
                g_overlay->damage(FL_DAMAGE_ALL);   // 只标记自己
            }
        }
    } else {
        lastStep = -1;
        lastLaunching = false;
    }

    // ★ 推进页面淡入动画（60fps），但带硬上限，防止空转烧 CPU
    {
        static int  fastFrames = 0;
        bool needMore = false;
        for (int i = 0; i < P_COUNT; ++i) {
            if (!g_pages[i]) continue;
            if (g_pages[i]->fadeT < PageBase::FADE_MAX) needMore |= g_pages[i]->tickFade();
        }
        if (g_aboutPage && g_aboutPage->fadeT < PageBase::FADE_MAX)
            needMore |= g_aboutPage->tickFade();

        // 拉取进行中：用 50ms 定时器，百分比肉眼可见地跳；否则 250ms 待机
        // ★ 带超时保护：状态卡在 1 超过 60 秒就强制复位（防止定时器永久空转烧 CPU）
        {
            static DWORD t1 = 0, t2 = 0, t3 = 0;
            DWORD now = GetTickCount();
            if (g_mcVersState.load() == 1) { if (!t1) t1 = now; else if (now - t1 > 60000) { g_mcVersState = 3; t1 = 0; } }
            else t1 = 0;
            if (g_modState.load() == 1) { if (!t2) t2 = now; else if (now - t2 > 60000) { g_modState = 3; t2 = 0; } }
            else t2 = 0;
            if (g_modVerState.load() == 1) { if (!t3) t3 = now; else if (now - t3 > 60000) { g_modVerState = 3; t3 = 0; } }
            else t3 = 0;
        }
        bool fetching = (g_mcVersState.load() == 1) ||
                        (g_modState.load() == 1) ||
                        (g_modVerState.load() == 1);
        bool overlayBusy = (g_overlay && g_overlay->visible());
        bool taskBoard = g_taskActive.load();   // ★ 下载任务面板：不需要高频 tick
        if (taskBoard && !overlayBusy) {
            fastFrames = 0;
            Fl::repeat_timeout(0.20, ui_tick, nullptr);   // 任务面板 200ms 足够
        } else if (fetching && !overlayBusy) {
            fastFrames = 0;
            Fl::repeat_timeout(0.05, ui_tick, nullptr);
        } else if (overlayBusy) {
            fastFrames = 0;
            Fl::repeat_timeout(0.12, ui_tick, nullptr);   // 浮层期间 120ms 足够
        } else if (needMore && fastFrames < 12) {
            ++fastFrames;
            Fl::repeat_timeout(0.018, ui_tick, nullptr);
        } else {
            fastFrames = 0;
    Fl::repeat_timeout(0.10, ui_tick, nullptr);   // 100ms：兼顾悬停响应与 CPU
        }
    }
}

int main(int argc, char** argv) {
    // 运行期平台检测
    {
        typedef LONG (WINAPI* RtlGetVersionFn)(PRTL_OSVERSIONINFOW);
        RTL_OSVERSIONINFOW osv{};
        osv.dwOSVersionInfoSize = sizeof(osv);
        bool ok = false;
        HMODULE nt = GetModuleHandleW(L"ntdll.dll");
        if (nt) {
            auto fn = (RtlGetVersionFn)GetProcAddress(nt, "RtlGetVersion");
            if (fn && fn(&osv) == 0) ok = (osv.dwPlatformId == VER_PLATFORM_WIN32_NT);
        }
        if (!ok) {
            MessageBoxW(nullptr,
                L"ReignLaunch 目前只支持 Windows 系统。\n\n"
                L"Linux / macOS 版本正在开发中，敬请期待。\n\n"
                L"点击「确定」后将自动退出。",
                L"ReignLaunch — 不支持的系统", MB_OK | MB_ICONWARNING | MB_SETFOREGROUND);
            return 1;
        }
        if (osv.dwMajorVersion < 10) {
            std::wstring m = L"ReignLaunch 需要 Windows 10 或更高版本。\n\n当前系统：Windows ";
            m += std::to_wstring(osv.dwMajorVersion) + L"." + std::to_wstring(osv.dwMinorVersion);
            m += L" (build " + std::to_wstring(osv.dwBuildNumber) + L")\n\n点击「确定」后将自动退出。";
            MessageBoxW(nullptr, m.c_str(), L"ReignLaunch — 系统版本过低", MB_OK | MB_ICONWARNING);
            return 1;
        }
    }
    // 命名互斥体跨进程可见；已存在说明另一个实例在跑
    HANDLE hSingle = CreateMutexW(nullptr, TRUE, L"Global\\ReignLaunch_SingleInstance_v1");
    if (hSingle && GetLastError() == ERROR_ALREADY_EXISTS) {
        // 找到已有窗口并前置
        HWND prev = FindWindowW(nullptr, L"Reign Launch");
        if (prev) {
            ShowWindow(prev, SW_RESTORE);
            SetForegroundWindow(prev);
        } else {
            MessageBoxW(nullptr, L"ReignLaunch 已经在运行了。", L"ReignLaunch",
                        MB_OK | MB_ICONINFORMATION);
        }
        CloseHandle(hSingle);
        return 0;
    }
    // 预初始化 C++ locale（MinGW 下工作线程首次构造 locale 会崩溃）
    try { std::locale::classic(); (void)std::locale(); } catch (...) {}
    // ★ 崩溃诊断：未捕获的 C++ 异常 / SEH 异常都写日志，方便定位
    installCrashHandlers();
    // ---- 初始化 core ----
    wchar_t appdata[MAX_PATH] = { 0 };
    SHGetFolderPathW(nullptr, CSIDL_APPDATA, nullptr, 0, appdata);
    g_dataDir = WToU8((fs::path(appdata) / L"ReignLaunch").wstring());
    g_cfgPath = WToU8((fs::path(appdata) / L"ReignLaunch" / L"config.json").wstring());
    LoadConfig();
    LoaderCacheInit();   // 预加载加载器版本缓存，避免首次进下载页卡顿
    // ★ 不在主线程同步扫描版本目录（网络盘 / 移动硬盘会卡死）
    //    先清空，窗口出现后由后台线程扫描
    g_versions.clear();
    g_selVersion = -1;
    g_hwnd = nullptr;

    // ---- 界面 ----
    apply_theme();

    const int W = 1060, H = 680, HEADER_H = 66;

    g_win = new MainWindow(W, H, "Reign Launch");
    g_win->color(clr_bg());
    // ★ 允许缩放：最小 900x600，最大不设限（但禁止最大化按钮）
    g_win->size_range(900, 600);
    g_win->begin();

    g_headerBg = new Fl_Box(0, 0, W, HEADER_H);
    g_btnMin   = new CaptionBtn(W - 88, 0, 42, HEADER_H, CaptionBtn::MIN_BTN);
    g_btnClose = new CaptionBtn(W - 46, 0, 42, HEADER_H, CaptionBtn::CLOSE_BTN);
    g_dlPill = new DownloadPill(W - 240, 0, 140, HEADER_H);
    g_headerBg->box(FL_FLAT_BOX);
    g_headerBg->color(clr_header());


    // 顶栏 Logo 文字
    Fl_Box* logo = new Fl_Box(24, 0, 200, HEADER_H, "ReignLaunch");
    logo->labelfont(FL_HELVETICA_BOLD);
    logo->labelsize(20);
    logo->labelcolor(clr_text());
    logo->align(FL_ALIGN_LEFT | FL_ALIGN_INSIDE);

    int tx = 220;   // 避开左侧 Logo
    for (int i = 0; i < P_COUNT; ++i) {
        TabButton* tb = new TabButton(tx, 17, 86, 32, kTabNames[i], i);
        if (g_tabCount < 8) g_tabBtn[g_tabCount++] = tb;   // 登记，供布局时重排
        tx += 92;
    }

    const int CH = H - HEADER_H;

    pageLaunch   = new PageLaunch(W, CH);
    pageDownload = new PageDownload(W, CH);
    (void)0;   // 实例页已并入启动页左侧列表
    pageUser     = new PageUser(W, CH);
    pageSettings = new PageSettings(W, CH);
    PageSettings::active = pageSettings;
    g_resetSettings = []() { PageSettings::active->resetState(); };
    PageAbout* pageAbout = new PageAbout(W, CH);

    g_pages[P_LAUNCH]   = pageLaunch;
    g_pages[P_DOWNLOAD] = pageDownload;   // 恢复原下载页

    g_pages[P_USER]     = pageUser;
    g_pages[P_SETTINGS] = pageSettings;
    g_aboutPage         = pageAbout;

    for (int i = 0; i < P_COUNT; ++i) {
        g_pages[i]->position(0, HEADER_H);
        g_pages[i]->size(W, CH);
        setPageVisible(g_pages[i], false);
    }
    pageAbout->position(0, HEADER_H);
    pageAbout->size(W, CH);
    setPageVisible(pageAbout, false);

    // 浮层（最后创建，保证在最上层）
    // ★ 覆盖整个窗口（含顶栏），卡片在窗口正中
    g_overlay = new Overlay(0, 0, W, H);
    g_overlay->onCancel = []() {
        g_cancelLaunch = true;
        SetStatus(L"已取消");
        // ★ 不要再调 g_overlay->hide()：这里就是隐式的 hide() 回调链里，
        //   再调一次会和 hide() 互相重入，直接卡死主线程。
        g_launching = false;
    };
    g_overlay->onClose = []() {
        // ★ 同理：不能在这里调 hide()（onClose 本来就是 hide() 触发的）
        // 更新已启动：更新器已在等待本进程退出，直接结束进程
        if (g_updatePending) {
            g_updatePending = false;
            Fl::flush();
            ExitProcess(0);
        }
    };
    // ★ 在 show() 之前去掉标题栏（黑科技：FLTK 会转成 WS_POPUP，但没有系统标题栏）
    Log("[启动] border(0) 已设置");
    g_win->border(0);

    g_overlay->hide();
    Log("[启动] 即将 show()");
    // ★ 先让本进程拿到前台权限（否则 WS_POPUP 窗口只能显示在后台）
    {
        HWND fg = GetForegroundWindow();
        DWORD fgTid = fg ? GetWindowThreadProcessId(fg, nullptr) : 0;
        DWORD myTid = GetCurrentThreadId();
        if (fgTid && fgTid != myTid) {
            AttachThreadInput(myTid, fgTid, TRUE);
            SetForegroundWindow(fg);   // 先把前台"借"过来
            AttachThreadInput(myTid, fgTid, FALSE);
        }
        AllowSetForegroundWindow(ASFW_ANY);
    }
    g_win->show(argc, argv);
    Log("[启动] show() 完成");
    HWND hwndMain = (HWND)fl_xid(g_win);

    // ★ 最可靠的前台手段：模拟一次 ALT 按键，绕过 Windows 前台锁定
    {
        INPUT in[2] = {};
        in[0].type = INPUT_KEYBOARD; in[0].ki.wVk = VK_MENU;
        in[1].type = INPUT_KEYBOARD; in[1].ki.wVk = VK_MENU;
        in[1].ki.dwFlags = KEYEVENTF_KEYUP;
        SendInput(2, in, sizeof(INPUT));
    }
    Log("[启动] hwnd=" + std::to_string((long long)(intptr_t)hwndMain));
    // border(0) 后是 WS_POPUP：补 MINIMIZEBOX 保证任务栏最小化可用，并禁止最大化
    if (hwndMain) {
        LONG st = GetWindowLongW(hwndMain, GWL_STYLE);
        st &= ~WS_MAXIMIZEBOX;
        st |= WS_MINIMIZEBOX | WS_SYSMENU;
        // ★ WS_EX_APPWINDOW：让 WS_POPUP 窗口也出现在任务栏
        LONG exs = GetWindowLongW(hwndMain, GWL_EXSTYLE);
        exs &= ~WS_EX_TOOLWINDOW;
        exs |= WS_EX_APPWINDOW;
        SetWindowLongW(hwndMain, GWL_EXSTYLE, exs);
        SetWindowLongW(hwndMain, GWL_STYLE, st);
        // ★ 居中到屏幕工作区（border(0) 后 FLTK 不再自动居中）
        {
            RECT wa{ 0, 0, GetSystemMetrics(SM_CXSCREEN), GetSystemMetrics(SM_CYSCREEN) };
            SystemParametersInfoW(SPI_GETWORKAREA, 0, &wa, 0);   // 避开任务栏
            RECT wr; GetWindowRect(hwndMain, &wr);
            int ww = wr.right - wr.left, wh = wr.bottom - wr.top;
            int x = wa.left + (wa.right - wa.left - ww) / 2;
            int y = wa.top + (wa.bottom - wa.top - wh) / 2;
            if (x < wa.left) x = wa.left;
            if (y < wa.top) y = wa.top;
            SetWindowPos(hwndMain, nullptr, x, y, 0, 0,
                         SWP_NOSIZE | SWP_NOZORDER | SWP_NOACTIVATE);

            // ★ 强制到前台：AttachThreadInput 绕过 Windows 前台锁定
            {
                DWORD fgTid = GetWindowThreadProcessId(GetForegroundWindow(), nullptr);
                DWORD myTid = GetCurrentThreadId();
                bool attached = false;
                if (fgTid && fgTid != myTid) {
                    attached = (AttachThreadInput(myTid, fgTid, TRUE) != 0);
                }
                ShowWindow(hwndMain, SW_SHOW);
                AllowSetForegroundWindow(ASFW_ANY);
                SetWindowPos(hwndMain, HWND_TOP, 0, 0, 0, 0,
                             SWP_NOMOVE | SWP_NOSIZE | SWP_SHOWWINDOW);
                BringWindowToTop(hwndMain);
                SetForegroundWindow(hwndMain);
                SetActiveWindow(hwndMain);
                if (attached) AttachThreadInput(myTid, fgTid, FALSE);
            }
        }
    }
    if (hwndMain) {
        SetWindowPos(hwndMain, nullptr, 0, 0, 0, 0, SWP_NOMOVE | SWP_NOSIZE | SWP_NOZORDER | SWP_FRAMECHANGED);
        HICON hi = LoadIconW(GetModuleHandleW(nullptr), MAKEINTRESOURCEW(100));
        if (!hi) hi = LoadIconW(nullptr, (LPCWSTR)IDI_APPLICATION);
        if (hi) {
            SendMessageW(hwndMain, WM_SETICON, ICON_BIG,   (LPARAM)hi);
            SendMessageW(hwndMain, WM_SETICON, ICON_SMALL, (LPARAM)hi);
        }
    }
    // ★ 无边框窗口：自定义 WndProc（拖动 / 缩放 / 去掉最大化）
    {
        static WNDPROC oldProc = nullptr;
        WNDPROC newProc = [](HWND h, UINT m, WPARAM w, LPARAM l) -> LRESULT {
            // ★ 原生悬停校正定时器（不依赖 FLTK 事件循环）
            const UINT_PTR HOVER_TID = 0x524C48;   // "RLH"
            if (m == WM_CREATE) {
                SetTimer(h, HOVER_TID, 80, nullptr);
            } else if (m == WM_TIMER && w == HOVER_TID) {
                UpdateHover();
                return 0;
            } else if (m == WM_DESTROY) {
                KillTimer(h, HOVER_TID);
            }


            // 去掉最大化
            if (m == WM_SYSCOMMAND && (w & 0xFFF0) == SC_MAXIMIZE) return 0;

            // 限制最大尺寸 = 屏幕 95%
            if (m == WM_GETMINMAXINFO) {
                auto* mmi = (MINMAXINFO*)l;
                mmi->ptMaxTrackSize.x = (LONG)(GetSystemMetrics(SM_CXSCREEN) * 0.95);
                mmi->ptMaxTrackSize.y = (LONG)(GetSystemMetrics(SM_CYSCREEN) * 0.95);
            }

            // ★ 无边框窗口的缩放：鼠标在边缘 6px 内时走系统缩放
            if (m == WM_NCHITTEST) {
                LRESULT hit = CallWindowProcW(oldProc, h, m, w, l);
                if (hit != HTCLIENT) return hit;   // 交给系统处理
                POINT pt{ GET_X_LPARAM(l), GET_Y_LPARAM(l) };
                ScreenToClient(h, &pt);
                RECT rc; GetClientRect(h, &rc);
                const int B = 6;   // 边缘宽度
                bool L = pt.x < B, R = pt.x >= rc.right - B;
                bool T = pt.y < B, Bt = pt.y >= rc.bottom - B;
                if (T && L) return HTTOPLEFT;
                if (T && R) return HTTOPRIGHT;
                if (Bt && L) return HTBOTTOMLEFT;
                if (Bt && R) return HTBOTTOMRIGHT;
                if (L) return HTLEFT;
                if (R) return HTRIGHT;
                if (T) return HTTOP;
                if (Bt) return HTBOTTOM;
                // ★ 顶部 66px（标题栏区）空白处 = 拖动窗口
                if (pt.y < 66) {
                    // 最小化 / 关闭 / 下载指示器区域：交还 FLTK 处理
                    if (pt.x >= rc.right - 250 && pt.x < rc.right - 8) return HTCLIENT;
                    // 顶部标签按钮区域也交还 FLTK
                    if (pt.y >= 15 && pt.y < 51 && pt.x >= 214 && pt.x < 590) return HTCLIENT;
                    return HTCAPTION;
                }
                return HTCLIENT;
            }
            return CallWindowProcW(oldProc, h, m, w, l);
        };
        oldProc = (WNDPROC)SetWindowLongPtrW(hwndMain, GWLP_WNDPROC, (LONG_PTR)newProc);
        // ★ 立刻启动原生定时器（WM_CREATE 已过去，此时设不上）
        SetTimer(hwndMain, 0x524C48, 80, nullptr);
    }



    // ★ 启动时版本清单三级准备：内置 → 磁盘缓存 → 后台网络刷新
    {
        std::vector<McVer> cached;
        if (LoadManifestCache(cached) && !cached.empty()) {
            { std::lock_guard<std::mutex> lk(g_mcVersMutex); g_mcVers = std::move(cached); }
        } else {
            // 没缓存就用内置清单，保证下载页打开就有内容
            std::vector<McVer> builtin;
            SeedBuiltinVersions(builtin);
            { std::lock_guard<std::mutex> lk(g_mcVersMutex); g_mcVers = std::move(builtin); }
        }
        g_mcVersState = 2;   // 已有可显示数据
    }
    // 然后后台刷新（不阻塞 UI，也不影响已显示的缓存内容）
    Fl::add_timeout(0.5, [](void*) {
        std::thread([]() {
            try { std::locale::classic(); } catch (...) {}
            FetchManifestThread();
        }).detach();
    });
    // ★ 后台扫描版本目录（替代 main 里的同步 ScanVersions，避免启动卡死）
    Fl::add_timeout(0.1, [](void*) {
        if (g_appClosing.load()) return;
        if (g_scanWorker.exchange(true)) return;
        std::thread([]() {
            try { std::locale::classic(); } catch (...) {}
            ScanVersions();
            g_scanWorker = false;
            g_needScanVersions = true;   // 通知 UI 线程刷新列表
        }).detach();
    });

    // 启动时后台预加载所有账号头像
    // ★ 走 g_avatarFetching 标志，避免和 ui_tick 里的头像加载重复启动，
    //   原来两处各起一次 → 同一批头像被并发拉两遍。
    Fl::add_timeout(1.2, [](void*) {
        if (g_appClosing.load()) return;
        if (g_avatarFetching.exchange(true)) return;
        std::thread([]() {
            try { std::locale::classic(); } catch (...) {}
            RefreshAllAvatars(true);   // ★ 启动时强制重拉联网账号的头像
            g_avatarFetching = false;
        }).detach();
    });

    doSwitch(P_LAUNCH);
    g_win->redraw();

    g_pageLaunchPtr = pageLaunch;

    Fl::add_handler(PageSettings::globalHook);   // 滑条拖动（绕过控件内派发）
    Fl::add_timeout(0.25, ui_tick);
    // ★ 窗口关闭钩子：置退出标志 → 立刻掐断网络 → 让后台线程收尾 → 硬退出
    //   原来只等 1 秒，下载线程还卡在 WinHTTP 里，进程退不掉，
    //   表现就是「点关闭没反应，只能任务管理器结束」。
    g_win->callback([](Fl_Widget*, void*) {
        if (g_appClosing.exchange(true)) return;   // 防止重复触发
        g_cancelLaunch = true;
        g_dlCancel = true;
        g_msCancel = true;
        // ★ 先强制存盘，避免 ExitProcess 打断写盘导致 config.json 损坏
        try { SaveConfig(); } catch (...) {}
        Fl::flush();
        // 掐断所有在途 HTTP，让后台线程的阻塞调用立刻返回
        std::thread([]() { HttpAbortAll(); }).detach();
        // ★ 释放游戏进程句柄（启动器退出后游戏继续跑，但句柄必须还回去）
        GameProcClose();
        // ★ 用独立线程延时强制退出：窗口关闭后 FLTK 事件循环可能已停，
        //   add_timeout 不会再触发，导致进程残留。
        std::thread([]() {
            std::this_thread::sleep_for(std::chrono::milliseconds(350));
            try { SaveConfig(); } catch (...) {}
            LogFlush();
            ExitProcess(0);
        }).detach();
        Fl::add_timeout(0.30, [](void*) { ExitProcess(0); });   // 双保险
    });

    int rc = Fl::run();
    return rc;
}