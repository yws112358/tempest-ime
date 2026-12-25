/*
 * PaladinsIME —— 通过 Tempest 加载的原生 DLL mod（多 Tab 聊天窗版）。
 *
 * 能力：
 *   内嵌聊天窗，顶部并排 4 个 Tab：系统 / 派对 / 队伍 / 私聊；
 *   每个 Tab 独立显示该分组的消息，各自带滚动位置；
 *   一个 EDIT 输入框，随 Tab 切换恢复各自草稿；
 *   私聊 Tab 有下拉选最近私聊好友；
 *   输入框 Tab 翻译 + 回车自动翻译后发送（多语言，auto 源语识别）；
 *   收到的外语消息自动翻译成中文。
 *
 * 操作：
 *   Ctrl+Enter  打开/收起聊天窗（热键可在 ime.ini 调整）
 *   Tab         输入框：原文 ↔ 译文来回切换
 *   回车        发送：中文先自动翻成英文再发（可在 ini 关闭）
 *   Esc         收起聊天窗
 *   F1/F2/F3/F4 切换 Tab：队伍 / 派对 / 私聊 / 系统
 *   /w 名字 内容  指定私聊对象；/r 内容 回复最近私信
 *
 * 安全：只读 hook、永远转调原函数、trampoline 在近邻分配、改字时暂停同进程线程；
 *       游戏线程只做内存拷贝，网络/日志/翻译全在后台线程。
 *
 * 依赖：user32/gdi32/imm32/kernel32/winhttp，纯 Win32，MinGW 直接编译。
 */
#define WINVER        0x0A00
#define _WIN32_WINNT  0x0A00
#define UNICODE
#define _UNICODE

#define WIN32_LEAN_AND_MEAN
#include <windows.h>
#include <windowsx.h>
#include <imm.h>
#include <winhttp.h>
#include "chat.h"
#include <stdio.h>
#include <stdlib.h>
#include <stdarg.h>
#include <string.h>
#include <wchar.h>
#include <ctype.h>

#ifndef EM_SETCUEBANNER
#define EM_SETCUEBANNER 0x1501
#endif

/* ---- 自定义消息 / 常量 ---- */
#define WM_APP_ACTIVATE   (WM_APP + 1)
#define WM_APP_TRDONE     (WM_APP + 2)
#define HOTKEY_ID         0xB001   /* Ctrl+Enter 输入模式 */
#define HOTKEY_F3         0xB002   /* F3 主开关：激活/关闭聊天窗 */
#define TIMER_PASSIVE     1        /* 被动模式超时隐藏计时器 */

#define MSG_PER_TAB       120            /* 每个 Tab 保留的消息条数 */
#define MSG_GAP           7
#define PANEL_PAD         10
#define TITLE_H           36
#define INPUT_H           32            /* 输入框高度：调矮一些 */
#define MAX_REPLY         64
#define MAX_WHISPER_RECENT 12            /* 私聊下拉缓存上限 */
#define MAX_DRAFT          4096
#define TIMER_PASSIVE     1        /* 被动模式 fade 计时器 */
#define TIMER_FADE2       2        /* 被动模式 fade2 → 完全隐藏 */
#define TIMER_GAMECHECK   3        /* 每 500ms 检测游戏是否还在前台 */
#define PASSIVE_FADE1_MS  3000
#define PASSIVE_FADE2_MS  2500
#define PASSIVE_ALPHA     80       /* 被动模式初始半透明度 */

/* ---- Tab 枚举（顶部 5 个，新增"综合" ---- */
enum { TAB_SYSTEM = 0, TAB_PARTY = 1, TAB_TEAM = 2, TAB_WHISPER = 3, TAB_ALL = 4, TAB_COUNT = 5 };

/* ---- 运行期状态 ---- */
static HINSTANCE g_hInst        = NULL;
static HANDLE    g_hThread      = NULL;
static HWND      g_hMsgWin      = NULL;   /* 隐藏消息窗，承载 RegisterHotKey */
static HWND      g_hEdit        = NULL;   /* 输入框（唯一，Tab 切换时换草稿） */
static HWND      g_hPanel       = NULL;   /* 聊天窗容器 */
static HWND      g_hCombo       = NULL;   /* 私聊 Tab 的好友下拉（ComboBox） */
static WNDPROC   g_EditOldProc  = NULL;
static HFONT     g_fontLog      = NULL;
static HFONT     g_fontTitle    = NULL;

static UINT32    g_mods         = MOD_CONTROL;
static UINT      g_vk           = VK_RETURN;
static UINT32    g_modsMain     = 0;          /* F3 主开关修饰键（默认无，即单独 F3） */
static UINT      g_vkMain       = VK_F3;      /* F3 主开关 VK 码 */
static int       g_posX         = CW_USEDEFAULT;
static int       g_posY         = CW_USEDEFAULT;
static BOOL      g_userPos      = FALSE;
static int       g_width        = 720;
static int       g_height       = 500;
static int       g_alpha        = 255;   /* 窗口级 alpha 固定 255！背景透明度靠 PaintPanel 里 AlphaBlend */

static DWORD     g_ourTid       = 0;
static DWORD     g_gameTid      = 0;
static HWND      g_gameHwnd     = NULL;
static HWND      g_gameRoot     = NULL;    /* 游戏主窗口（GA_ROOT），用于 z-order + 前台检测 */
static BOOL      g_attached     = FALSE;
static BOOL      g_active       = FALSE;   /* Ctrl+Enter 输入激活状态 */
static BOOL      g_dragging     = FALSE;   /* 中间区域拖拽中 */
static POINT     g_dragStartPt;            /* 拖拽起始点（屏幕坐标） */
static BOOL      g_committing   = FALSE;
static BOOL      g_stop         = FALSE;

static const WCHAR *kMsgClass   = L"PaladinsIME_Msg";
static const WCHAR *kPanelClass = L"PaladinsIME_Chat";

/* ---- 翻译状态（输入框） ---- */
static CRITICAL_SECTION g_trLock;
static BOOL  g_trEnabled  = TRUE;
/* 翻译后端：0=Google translateHtml(原版) 1=DeepL 2=百度 3=Google v2 4=Microsoft Azure
 * 5=Google 免费 web(translate_a/single, 无需key) 6=Microsoft Edge 免费(无需key)
 * 7=Volcengine CRX 免费(无需key)
 * 可用 ini [translate] provider=google|deepl|baidu|microsoft|googlev2
 *                   |googlefree|msfree|volcfree 配置；
 * 不配时按 url/key 自动识别，识别不出用 google（原版行为）。 */
enum { TR_GOOGLE = 0, TR_DEEPL = 1, TR_BAIDU = 2, TR_GOOGLEV2 = 3, TR_MICROSOFT = 4,
       TR_GOOGLEFREE = 5, TR_MSFREE = 6, TR_VOLCFREE = 7 };
static int   g_trProvider = TR_GOOGLE;
static WCHAR g_trKeyW[128]  = L"AIzaSyATBXajvzQLTDHEQbcpq0Ihe0vWDHmO520";
static WCHAR g_trAppIdW[128] = L"";   /* 百度 appid */
static WCHAR g_trRegionW[64] = L"";   /* Microsoft Azure 区域，如 eastus */
static WCHAR g_trUrlW[512]  = L"https://translate-pa.googleapis.com/v1/translateHtml";
static DWORD g_trTimeoutMs  = 12000;
/* 当前生效的 provider key（如 "googlefree"/"deepl"/"microsoft"），
 * Lua 快照里回写，用于界面高亮下拉项；切换时实时更新并写回 ini。 */
static WCHAR g_trActiveKeyW[40] = L"google";

/* ---- 翻译接口候选列表（供 Lua 下拉菜单）----
 * 来源：3 个内置免费接口（永远可用）+ ini [translate] providers= 行列出的接口。
 * 每个候选标记是否需要 api-key，以及当前 ini 是否已填 key（没填=不可用）。 */
#define TR_PROVIDERS_MAX 12
typedef struct {
    WCHAR key[32];        /* 机器 key：googlefree/msfree/volcfree/google/deepl/baidu/microsoft/googlev2 */
    WCHAR label[64];      /* 界面显示名 */
    BOOL  needKey;        /* 该接口是否需要 api-key */
    BOOL  filled;         /* ini 是否已填 key（needKey=TRUE 且 key 非空才算可用） */
} TrProviderEntry;
static TrProviderEntry g_trProviders[TR_PROVIDERS_MAX];
static int   g_trProviderCount = 0;
static CRITICAL_SECTION g_trListLock;
/* Tab 翻译默认 auto→en，让 Google 自动识别源语言（兼容俄语/葡语/西语等） */
static WCHAR g_trFromW[16]  = L"auto";
static WCHAR g_trToW[16]    = L"en";
static WCHAR g_srcText[4096] = L"";
static WCHAR g_dstText[4096] = L"";
static DWORD g_gen        = 0;
static DWORD g_doneGen    = 0;
static BOOL  g_trBusy     = FALSE;
static BOOL  g_showingTr  = FALSE;
static WCHAR g_shownTrText[4096] = L"";  /* 上次显示译文时 EDIT 里的完整文本，用于判断用户是否改过 */
static BOOL  g_selfChange = FALSE;
static BOOL  g_doneOk     = FALSE;
static WCHAR g_trPrefix[128] = L"";       /* 当前翻译要跳过的命令前缀（/r 名字 /t 等） */

/* 回车时若文本需要翻译：先翻译，完成后再发 */
static BOOL  g_sendPending = FALSE;
static int   g_pendCh      = 0;
static WCHAR g_pendRec[MAX_REPLY] = L"";

/* ---- 收到消息的翻译（外语 → 中文） ---- */
static BOOL  g_trInEnabled = TRUE;
static WCHAR g_trInFromW[16] = L"auto";
static WCHAR g_trInToW[16]   = L"zh-CN";
static BOOL  g_showSystem    = FALSE;
static BOOL  g_autoTrSend    = TRUE;
static BOOL  g_luaUi         = FALSE;   /* ini [ui] lua=1：翻译不受 g_active 限制 */

/* Lua overlay 模式：原生 EDIT 覆盖对齐到 ImGui 输入框占位坐标。
 * x/y/w/h 由 Lua 每帧通过 EDIT| 命令写入（屏幕坐标） */
static int   g_luaEditX = 0, g_luaEditY = 0, g_luaEditW = 0, g_luaEditH = 0;
static BOOL  g_luaEditScreenCoords = TRUE; /* ini [ui] edit_screen_coords */
static int   g_luaEditYOffset = 0;  /* Lua 输入槽与原生 EDIT 的上下微调 */
static int   g_luaEditXOffset = 0;  /* 左右微调，修正 x 方向贴合 */
/* EDIT 上次 SetWindowPos 的值（必须用实际落位值做缓存，否则会误判跳过） */
static int   g_luaEditLastX = -1, g_luaEditLastY = -1, g_luaEditLastW = -1, g_luaEditLastH = -1;
static BOOL  g_luaEditSeen = FALSE;     /* 是否收到过 EDIT| 坐标 */
static DWORD g_luaEditTick = 0;         /* 最近一次坐标更新时间，用于超时隐藏 */
static BOOL  g_luaVisible  = TRUE;      /* F3 主开关：整个 ImGui 面板是否显示（默认开） */

static WCHAR g_iniPath[768] = L"ime.ini";

/* ---- 消息模型：每个 Tab 独立 ---- */
typedef struct {
    DWORD id;
    int   ch;
    int   out;
    WCHAR sender[64];
    WCHAR target[64];
    WCHAR text[512];
    WCHAR tr[512];
    int   trState;      /* 0=待翻译 1=翻译中 2=有译文 3=不需要/失败 */
} Msg;

typedef struct {
    Msg   msgs[MSG_PER_TAB];
    int   head;
    int   count;
    DWORD lastId;        /* 最新一条 id（去重/增量用） */
    int   scroll;        /* 当前 Tab 的独立滚动位置 */
    int   unread;        /* 未读数（用户切走 Tab 时累加，切回来清零） */
    BOOL  dirty;         /* 翻译线程完成后用于触发重绘 */
} TabBuf;

static TabBuf   g_tabs[TAB_COUNT];
static CRITICAL_SECTION g_msgLock;
static DWORD    g_lastSeq = 0;

/* ---- 当前选中 Tab / 草稿 ---- */
static int      g_curTab     = TAB_ALL;
static WCHAR    g_drafts[TAB_COUNT][MAX_DRAFT];   /* 每个 Tab 记住未发送的草稿 */

/* ---- 私聊相关 ---- */
static WCHAR    g_replyTo[MAX_REPLY] = L"";       /* 私聊 Tab 当前发送对象 */
static WCHAR    g_whisperRecent[MAX_WHISPER_RECENT][MAX_REPLY]; /* 下拉缓存 */
static int      g_whisperRecentCount = 0;
static WCHAR    g_ownName[64] = L"";              /* 本机玩家名，从自己发出的消息里学到 */

/* ---- Tab 绘制 / 命中 ---- */
static RECT     g_tabRects[TAB_COUNT];
static int      g_tabCount = 0;
typedef struct { int index; RECT rc; } RowHit;
static RowHit   g_rows[MSG_PER_TAB];
static int      g_rowCount = 0;
static int      g_contentH  = 0;
static int      g_chatAreaH = 0;

static WCHAR    g_status[160] = L"";
static int      g_titleH = TITLE_H;

static HANDLE     g_chatTrEvt = NULL;
static HANDLE     g_chatTrThread = NULL;
static volatile BOOL g_chatTrStop = FALSE;

/* 主题配色 */
#define COL_PANEL_BG   RGB(14, 38, 72)        /* 深蓝底色 */
#define COL_PANEL_BD   RGB(90, 175, 240)       /* 亮蓝边框 */
#define COL_PANEL_BUSY RGB(130, 220, 255)       /* 高亮 */
#define COL_PANEL_TR   RGB(72, 215, 175)        /* 翻译成功 */
#define COL_EDIT_BG    RGB(20, 44, 82)         /* 输入框深蓝 */
#define COL_TEXT       RGB(240, 248, 255)       /* 主文字白蓝 */
#define COL_DIM        RGB(150, 180, 210)       /* 次要文字 */
#define COL_ORIG       RGB(120, 150, 185)       /* 原文灰色 */
#define COL_ACCENT     RGB(130, 210, 255)       /* 强调色 */
#define COL_BAD        RGB(255, 160, 140)       /* 错误红色 */

/* ---- 前置声明 ---- */
static void ComputeAutoPos(int *x, int *y);
static DWORD g_uiThreadId = 0;   /* 创建 Panel 的线程 ID（UI 线程） */

static void InvalidatePanel(void)
{
    if (!g_hPanel) return;
    InvalidateRect(g_hPanel, NULL, FALSE);
    /* UpdateWindow 必须在创建窗口的同一线程（UI 线程）调用！
     * hook 线程里调用的话只 InvalidateRect（标记脏区），UI 线程会自然派发 WM_PAINT */
    if (g_uiThreadId && GetCurrentThreadId() == g_uiThreadId) {
        UpdateWindow(g_hPanel);   /* 同步派发 WM_PAINT，强制 PaintPanel 填充 g_tabRects */
    }
}
static void SetStatus(const WCHAR *fmt, ...);
static void HideOverlay(BOOL refocus);
static void PerformSend(int ch, const WCHAR *rec, const WCHAR *body);
static void SwitchTab(int tab, BOOL focusEdit);
static int  TabForChannel(int ch, int out, const WCHAR *target);
static void SetChatWindowMode(BOOL f3on);
static void ActivateProxy(void);
static void CaptureGameFocus(void);
static void PublishSnapshot(void);
static void LuaEditShow(BOOL show);   /* lua 模式：把原生 EDIT 移到覆盖坐标并显示/隐藏+焦点 */

/* ------------------------------------------------------------------ */
/* 配置读取                                                            */
/* ------------------------------------------------------------------ */
static int CfgInt(const WCHAR *section, const WCHAR *key, int def, int lo, int hi)
{
    int v = (int)GetPrivateProfileIntW(section, key, (DWORD)def, g_iniPath);
    if (v < lo) v = lo;
    if (v > hi) v = hi;
    return v;
}
static void CfgStr(const WCHAR *section, const WCHAR *key, WCHAR *dst, int cap, const WCHAR *def)
{
    GetPrivateProfileStringW(section, key, def, dst, (DWORD)cap, g_iniPath);
}

static BOOL FileExistsW(const WCHAR *p)
{
    DWORD a = GetFileAttributesW(p);
    return (a != INVALID_FILE_ATTRIBUTES) && !(a & FILE_ATTRIBUTE_DIRECTORY);
}

/* 候选 ini 必须带核心段才算有效；否则一个只有 "pos" 的残缺文件会抢占配置。
 * 已知问题：旧版用相对路径 ".\\ime.ini" 写回，在 Binaries\Win64 生成了残缺 ini，
 * 导致 [ui] lua=1 读不到、lua 模式失效。 */
static BOOL IniLooksConfigured(const WCHAR *path)
{
    WCHAR sections[512];
    DWORD n = GetPrivateProfileSectionNamesW(sections, 512, path);
    if (n == 0) return FALSE;
    /* 至少要有一个核心段（hotkey/translate/chat），只有 [window] 的不算 */
    for (const WCHAR *s = sections; *s; s += wcslen(s) + 1) {
        if (_wcsicmp(s, L"hotkey") == 0 ||
            _wcsicmp(s, L"translate") == 0 ||
            _wcsicmp(s, L"chat") == 0) {
            return TRUE;
        }
    }
    return FALSE;
}

/* ------------------------------------------------------------------ */
/* 翻译接口 key ↔ 枚举 映射 + 候选列表构建                              */
/* ------------------------------------------------------------------ */

/* 前向声明：ApplyTrProviderKey 会调用 LoadPlatformConfig 加载对应平台的 url/key */
static void LoadPlatformConfig(const WCHAR *provKey);

/* 把 provider 机器 key（如 "googlefree"/"deepl"）转成枚举 + 同时设置
 * g_trActiveKeyW。返回 FALSE 表示未识别的 key。
 * 注意：内置免费接口（googlefree/msfree/volcfree）不读 ini 的 url/key，
 *       URL 与请求格式硬编码在 TranslateChunkAs / HttpPostJson 里。 */
static BOOL ApplyTrProviderKey(const WCHAR *key)
{
    if (!key || !key[0]) return FALSE;
    /* 统一小写比对，同时记录原始 key 到 g_trActiveKeyW */
    WCHAR lk[40];
    wcsncpy(lk, key, 39); lk[39] = 0;
    for (WCHAR *p = lk; *p; ++p) *p = (WCHAR)towlower(*p);

    if (!wcscmp(lk, L"googlefree") || !wcscmp(lk, L"google_free")) {
        g_trProvider = TR_GOOGLEFREE;
        wcsncpy(g_trActiveKeyW, L"googlefree", 39);
    } else if (!wcscmp(lk, L"msfree") || !wcscmp(lk, L"microsoft_free")) {
        g_trProvider = TR_MSFREE;
        wcsncpy(g_trActiveKeyW, L"msfree", 39);
    } else if (!wcscmp(lk, L"volcfree") || !wcscmp(lk, L"volcengine_free")) {
        g_trProvider = TR_VOLCFREE;
        wcsncpy(g_trActiveKeyW, L"volcfree", 39);
    } else if (!wcscmp(lk, L"google")) {
        g_trProvider = TR_GOOGLE;
        wcsncpy(g_trActiveKeyW, L"google", 39);
    } else if (!wcscmp(lk, L"deepl")) {
        g_trProvider = TR_DEEPL;
        wcsncpy(g_trActiveKeyW, L"deepl", 39);
    } else if (!wcscmp(lk, L"baidu")) {
        g_trProvider = TR_BAIDU;
        wcsncpy(g_trActiveKeyW, L"baidu", 39);
    } else if (!wcscmp(lk, L"microsoft") || !wcscmp(lk, L"azure")) {
        g_trProvider = TR_MICROSOFT;
        wcsncpy(g_trActiveKeyW, L"microsoft", 39);
    } else if (!wcscmp(lk, L"googlev2") || !wcscmp(lk, L"google_v2")) {
        g_trProvider = TR_GOOGLEV2;
        wcsncpy(g_trActiveKeyW, L"googlev2", 39);
    } else {
        return FALSE;
    }
    g_trActiveKeyW[39] = 0;

    /* 切换后加载该平台的 url/key/appid/region（内置免费接口 url 硬编码） */
    LoadPlatformConfig(g_trActiveKeyW);
    return TRUE;
}

/* 某个 key 是否需要 api-key（内置免费接口不需要）。 */
static BOOL TrProviderNeedKey(const WCHAR *lk)
{
    if (!wcscmp(lk, L"googlefree") || !wcscmp(lk, L"msfree") ||
        !wcscmp(lk, L"volcfree")) return FALSE;
    return TRUE;
}

/* 按平台前缀读 ini 的 url/key/appid/region 到全局。
 * 每个平台用专属 key 名（deepl_url=/deepl_key=/baidu_appid=/microsoft_region= 等），
 * 这样 BuildTrProviderList 能精确判断每个平台是否填了 key。
 * 内置免费接口（googlefree/msfree/volcfree）url 硬编码，不读 ini。 */
static void LoadPlatformConfig(const WCHAR *provKey)
{
    WCHAR lk[40];
    wcsncpy(lk, provKey, 39); lk[39] = 0;
    for (WCHAR *p = lk; *p; ++p) *p = (WCHAR)towlower(*p);

    /* 先清空全局，避免上一个平台的配置残留 */
    g_trUrlW[0] = 0; g_trKeyW[0] = 0; g_trAppIdW[0] = 0; g_trRegionW[0] = 0;

    /* 内置免费接口：url 硬编码，无需读 ini */
    if (!wcscmp(lk, L"googlefree")) {
        wcscpy(g_trUrlW, L"https://translate.googleapis.com/translate_a/single");
        return;
    }
    if (!wcscmp(lk, L"msfree")) {
        wcscpy(g_trUrlW, L"https://edge.microsoft.com/translate/translatetext");
        return;
    }
    if (!wcscmp(lk, L"volcfree")) {
        wcscpy(g_trUrlW, L"https://translate.volcengine.com/crx/translate/v1/");
        return;
    }

    /* 各平台专属前缀 */
    const WCHAR *pfx = NULL;
    if      (!wcscmp(lk, L"google"))    pfx = L"google_";
    else if (!wcscmp(lk, L"deepl"))     pfx = L"deepl_";
    else if (!wcscmp(lk, L"baidu"))     pfx = L"baidu_";
    else if (!wcscmp(lk, L"microsoft")) pfx = L"microsoft_";
    else if (!wcscmp(lk, L"googlev2") || !wcscmp(lk, L"google_v2")) pfx = L"googlev2_";
    else return;

    /* 读 {pfx}url / {pfx}key / {pfx}appid / {pfx}region */
    WCHAR kn[48];
    _snwprintf(kn, 48, L"%lsurl", pfx);
    GetPrivateProfileStringW(L"translate", kn, L"", g_trUrlW, 511, g_iniPath);
    _snwprintf(kn, 48, L"%lskey", pfx);
    GetPrivateProfileStringW(L"translate", kn, L"", g_trKeyW, 127, g_iniPath);
    _snwprintf(kn, 48, L"%lsappid", pfx);
    GetPrivateProfileStringW(L"translate", kn, L"", g_trAppIdW, 127, g_iniPath);
    _snwprintf(kn, 48, L"%lsregion", pfx);
    GetPrivateProfileStringW(L"translate", kn, L"", g_trRegionW, 63, g_iniPath);

    /* google 平台给个默认 url/key（原版内置），若 ini 没填则用默认 */
    if (!wcscmp(lk, L"google")) {
        if (!g_trUrlW[0]) wcscpy(g_trUrlW, L"https://translate-pa.googleapis.com/v1/translateHtml");
        if (!g_trKeyW[0]) wcscpy(g_trKeyW, L"AIzaSyATBXajvzQLTDHEQbcpq0Ihe0vWDHmO520");
    }
}

/* 构建候选接口列表：永远内置 3 个免费接口，再解析 ini providers= 行
 * 列出的额外接口（deepl/baidu/microsoft/googlev2/google 等）。
 * providers 行格式：providers=deepl,baidu,microsoft,googlev2
 * 每个列出的接口：读对应 ini 的 url/key/appid 判断是否"已填"。 */
static void BuildTrProviderList(void)
{
    EnterCriticalSection(&g_trListLock);
    g_trProviderCount = 0;

    /* 1) 内置免费接口（永远可用，无需 key） */
    static const struct { const WCHAR *key; const WCHAR *label; BOOL needKey; } builtin[] = {
        { L"googlefree", L"Google 免费 (网络受限)", FALSE },
        { L"msfree",     L"Microsoft 免费",       FALSE },
        { L"volcfree",   L"Volcengine 免费",       FALSE },
    };
    for (int i = 0; i < 3 && g_trProviderCount < TR_PROVIDERS_MAX; ++i) {
        TrProviderEntry *e = &g_trProviders[g_trProviderCount++];
        wcsncpy(e->key, builtin[i].key, 31); e->key[31] = 0;
        wcsncpy(e->label, builtin[i].label, 63); e->label[63] = 0;
        e->needKey = builtin[i].needKey;
        e->filled = TRUE;   /* 内置接口永远视为已就绪 */
    }

    /* 2) ini providers= 行列出的额外接口 */
    WCHAR provList[512] = L"";
    GetPrivateProfileStringW(L"translate", L"providers", L"", provList, 511, g_iniPath);
    WCHAR *ctx = NULL;
    WCHAR *tok = wcstok(provList, L", \t", &ctx);
    while (tok && g_trProviderCount < TR_PROVIDERS_MAX) {
        /* 跳过已存在的（避免和内置重复） */
        BOOL dup = FALSE;
        for (int i = 0; i < g_trProviderCount; ++i) {
            if (!_wcsicmp(g_trProviders[i].key, tok)) { dup = TRUE; break; }
        }
        if (!dup) {
            /* 机器 key 归一化到小写 */
            WCHAR lk[40];
            wcsncpy(lk, tok, 39); lk[39] = 0;
            for (WCHAR *p = lk; *p; ++p) *p = (WCHAR)towlower(*p);

            /* 显示名映射 */
            const WCHAR *label = lk;
            if      (!wcscmp(lk, L"google"))    label = L"Google (translateHtml)";
            else if (!wcscmp(lk, L"deepl"))     label = L"DeepL";
            else if (!wcscmp(lk, L"baidu"))     label = L"百度翻译";
            else if (!wcscmp(lk, L"microsoft") || !wcscmp(lk, L"azure")) label = L"Microsoft Azure";
            else if (!wcscmp(lk, L"googlev2") || !wcscmp(lk, L"google_v2")) label = L"Google Cloud v2";

            TrProviderEntry *e = &g_trProviders[g_trProviderCount++];
            wcsncpy(e->key, lk, 31); e->key[31] = 0;
            wcsncpy(e->label, label, 63); e->label[63] = 0;
            e->needKey = TrProviderNeedKey(lk);

            /* 判断"已填"：读该平台专属 key 名，不依赖全局 g_trKeyW。
             * 内置免费接口不需要 key；其他平台必须 key 非空。
             * 百度额外要求 appid。 */
            e->filled = TRUE;
            if (e->needKey) {
                const WCHAR *pfx = NULL;
                WCHAR kn[48], val[128] = L"";
                if      (!wcscmp(lk, L"google"))    pfx = L"google_";
                else if (!wcscmp(lk, L"deepl"))     pfx = L"deepl_";
                else if (!wcscmp(lk, L"baidu"))     pfx = L"baidu_";
                else if (!wcscmp(lk, L"microsoft")) pfx = L"microsoft_";
                else if (!wcscmp(lk, L"googlev2"))  pfx = L"googlev2_";
                if (pfx) {
                    _snwprintf(kn, 48, L"%lskey", pfx);
                    GetPrivateProfileStringW(L"translate", kn, L"", val, 127, g_iniPath);
                    /* google 平台有内置默认 key，ini 没填也视为已填 */
                    if (!val[0] && wcscmp(lk, L"google") != 0) e->filled = FALSE;
                    /* 占位符防御：若 key 是"这里填xxx/你的xxx"这类模板文字，视为未填。
                     * 避免用户把 ini 里的示例占位符当真 key 用，导致下拉显示可用但请求必败。 */
                    if (e->filled && wcscmp(lk, L"google") != 0) {
                        if (wcsstr(val, L"这里填") || wcsstr(val, L"你的") ||
                            wcsstr(val, L"在这里") || wcsstr(val, L"请填写")) {
                            e->filled = FALSE;
                        }
                    }
                    if (!wcscmp(lk, L"baidu")) {
                        _snwprintf(kn, 48, L"%lsappid", pfx);
                        WCHAR appid[128] = L"";
                        GetPrivateProfileStringW(L"translate", kn, L"", appid, 127, g_iniPath);
                        if (!appid[0]) e->filled = FALSE;
                        /* 百度 appid 占位符防御 */
                        if (e->filled && (wcsstr(appid, L"这里填") || wcsstr(appid, L"你的"))) {
                            e->filled = FALSE;
                        }
                    }
                }
            }
        }
        tok = wcstok(NULL, L", \t", &ctx);
    }

    LeaveCriticalSection(&g_trListLock);
}

static void LoadConfig(void)
{
    WCHAR dllPath[MAX_PATH], exePath[MAX_PATH], path[768], buf[768];
    static const WCHAR *rels[] = {
        L"\\ime.ini",
        L"\\ChaosGame\\Config\\ime.ini",
        L"\\..\\ChaosGame\\Config\\ime.ini",
        L"\\..\\..\\ChaosGame\\Config\\ime.ini",
        L"\\..\\..\\..\\ChaosGame\\Config\\ime.ini",
    };
    WCHAR bases[2][MAX_PATH];
    WCHAR *s;
    BOOL found = FALSE;

    GetModuleFileNameW(g_hInst, dllPath, MAX_PATH);
    GetModuleFileNameW(NULL,    exePath, MAX_PATH);
    if ((s = wcsrchr(dllPath, L'\\'))) *s = 0;
    if ((s = wcsrchr(exePath, L'\\'))) *s = 0;
    wcscpy(bases[0], dllPath);
    wcscpy(bases[1], exePath);

    for (int b = 0; b < 2 && !found; ++b)
        for (int i = 0; i < (int)(sizeof(rels)/sizeof(rels[0])) && !found; ++i) {
            wcscpy(path, bases[b]);
            wcscat(path, rels[i]);
            if (FileExistsW(path) && IniLooksConfigured(path)) found = TRUE;
        }

    /* 没找到完整配置：优先用 dll 目录那份（哪怕暂时只有 pos），便于写回 */
    if (!found) {
        wcscpy(path, dllPath); wcscat(path, L"\\ime.ini");
        if (!FileExistsW(path)) {
            wcscpy(path, bases[1]); wcscat(path, L"\\ChaosGame\\Config\\ime.ini");
        }
    }
    wcscpy(g_iniPath, path);

    DWORD r;
    r = GetPrivateProfileIntW(L"hotkey", L"mods", 0xFFFFFFFF, path);
    if (r != 0xFFFFFFFF) g_mods = (UINT32)r;
    r = GetPrivateProfileIntW(L"hotkey", L"vk", 0xFFFFFFFF, path);
    if (r != 0xFFFFFFFF) g_vk = (UINT)r;
    /* F3 主开关也可配置（默认单独 F3） */
    r = GetPrivateProfileIntW(L"hotkey", L"main_mods", 0xFFFFFFFF, path);
    if (r != 0xFFFFFFFF) g_modsMain = (UINT32)r;
    r = GetPrivateProfileIntW(L"hotkey", L"main_vk", 0xFFFFFFFF, path);
    if (r != 0xFFFFFFFF) g_vkMain = (UINT)r;

    GetPrivateProfileStringW(L"window", L"pos", L"", buf, 128, path);
    if (buf[0]) { int x=0,y=0; if (swscanf(buf, L"%d,%d", &x, &y)==2){g_posX=x;g_posY=y;g_userPos=TRUE;} }
    r = GetPrivateProfileIntW(L"window", L"width", 0xFFFFFFFF, path);
    if (r != 0xFFFFFFFF) g_width = (int)r;
    r = GetPrivateProfileIntW(L"window", L"height", 0xFFFFFFFF, path);
    if (r != 0xFFFFFFFF) g_height = (int)r;
    r = GetPrivateProfileIntW(L"window", L"alpha", 0xFFFFFFFF, path);
    if (r != 0xFFFFFFFF) {
        g_alpha = (int)r;
        if (g_alpha < 60)  g_alpha = 60;
        if (g_alpha > 255) g_alpha = 255;
    }
    if (g_width < 480)  g_width = 480;
    if (g_height < 280) g_height = 280;

    r = GetPrivateProfileIntW(L"translate", L"enabled", 0xFFFFFFFF, path);
    if (r != 0xFFFFFFFF) g_trEnabled = (r != 0);
    CfgStr(L"translate", L"from", g_trFromW, 16,  L"auto");
    CfgStr(L"translate", L"to",   g_trToW,   16,  L"en");
    g_trTimeoutMs = (DWORD)CfgInt(L"translate", L"timeout_ms", 12000, 1000, 60000);

    /* provider：显式配置优先；否则按 url 自动识别。
     * provider 决定后，由 LoadPlatformConfig 读该平台专属 url/key/appid/region。 */
    {
        WCHAR prov[32] = L"";
        CfgStr(L"translate", L"provider", prov, 32, L"");
        if (prov[0]) {
            /* 显式 provider=xxx：用统一的 key→枚举映射 + 加载对应平台配置 */
            if (!ApplyTrProviderKey(prov)) {
                /* 未识别的 provider：回退到 google（原版行为） */
                ApplyTrProviderKey(L"google");
            }
        } else {
            /* 没配 provider：默认用 msfree（国内最稳的免费接口） */
            ApplyTrProviderKey(L"msfree");
        }
    }

    r = GetPrivateProfileIntW(L"chat", L"translate_in", 0xFFFFFFFF, path);
    if (r != 0xFFFFFFFF) g_trInEnabled = (r != 0);
    CfgStr(L"chat", L"in_from", g_trInFromW, 16, L"auto");
    CfgStr(L"chat", L"in_to",   g_trInToW,   16, L"zh-CN");
    r = GetPrivateProfileIntW(L"chat", L"show_system", 0xFFFFFFFF, path);
    if (r != 0xFFFFFFFF) g_showSystem = (r != 0);
    r = GetPrivateProfileIntW(L"chat", L"auto_translate_send", 0xFFFFFFFF, path);
    if (r != 0xFFFFFFFF) g_autoTrSend = (r != 0);
    r = GetPrivateProfileIntW(L"ui", L"lua", 0, path);
    g_luaUi = (r != 0);
    /* ImGui 输入槽与原生 EDIT 文字基线的微调（负数=EDIT 上移）。
     * GetPrivateProfileIntW 无符号返回，需显式转 int 才能支持负值。 */
    g_luaEditYOffset = (int)(INT32)GetPrivateProfileIntW(L"ui", L"edit_y_offset", 0, path);
    /* 左右微调，修正 x 方向贴合 */
    g_luaEditXOffset = (int)(INT32)GetPrivateProfileIntW(L"ui", L"edit_x_offset", 0, path);
    /* 1=ImGui 坐标已是屏幕坐标，不再 ClientToScreen（全屏/无边框默认） */
    /* ImGui(ImGui 坐标=游戏客户区坐标) → 顶层 EDIT(屏幕坐标) 需要 ClientToScreen。
     * 默认开启；只有极少数 ImGui 直接给屏幕坐标的构建才设 0。 */
    g_luaEditScreenCoords = GetPrivateProfileIntW(L"ui", L"edit_screen_coords", 0, path) != 0;

    /* 构建候选接口列表（内置 3 个免费 + ini providers= 行列出的），供 Lua 下拉 */
    BuildTrProviderList();
}

/* ------------------------------------------------------------------ */
/* 频道 → Tab 映射                                                     */
/* ------------------------------------------------------------------ */
/* 频道 → Tab 映射 */
static int TabForChannel(int ch, int out, const WCHAR *target)
{
    (void)out; (void)target;   /* 预留参数，后续可按 out/target 细分 */
    if (ch > 6) return TAB_SYSTEM;
    if (ch == ChatChannelWhisper()) return TAB_WHISPER;
    if (ch == ChatChannelParty() || ch == ChatChannelParty() + 1) return TAB_PARTY;
    if (ch == ChatChannelTeam()) return TAB_TEAM;
    return TAB_TEAM;
}

static const WCHAR *TabLabel(int tab)
{
    switch (tab) {
    case TAB_SYSTEM: return L"系统";
    case TAB_PARTY:  return L"组队";
    case TAB_TEAM:   return L"队伍";
    case TAB_WHISPER:return L"私聊";
    case TAB_ALL:    return L"综合";
    default:         return L"?";
    }
}

/* ------------------------------------------------------------------ */
/* 焦点/线程绑定辅助                                                    */
/* ------------------------------------------------------------------ */
static BOOL AttachToGame(void)
{
    if (g_attached || !g_gameTid || g_gameTid == g_ourTid) return FALSE;
    if (AttachThreadInput(g_ourTid, g_gameTid, TRUE)) { g_attached = TRUE; return TRUE; }
    return FALSE;
}
static void DetachFromGame(void)
{
    if (g_attached) { AttachThreadInput(g_ourTid, g_gameTid, FALSE); g_attached = FALSE; }
}

/* Win+D / ALT+TAB 回到游戏后，原生 EDIT 的输入焦点丢失（聊天流照常翻译，
 * 但 EDIT 收不到键盘）。只在"游戏前台"状态从无到有的上升沿恢复一次焦点，
 * 不做周期性抢焦点——否则会把用户点标签/按 ESC 的焦点反复抢回 EDIT。 */
static void RecoverEditFocus(void)
{
    static BOOL wasGameForeground = FALSE;
    if (!g_luaUi || !g_active || !g_hEdit || !IsWindow(g_hEdit)) {
        wasGameForeground = FALSE;
        return;
    }
    HWND fg = GetForegroundWindow();
    HWND root = fg ? GetAncestor(fg, GA_ROOT) : NULL;
    BOOL nowGame = (root && g_gameRoot && root == g_gameRoot);
    BOOL rising = nowGame && !wasGameForeground;   /* 刚从桌面/别的程序切回游戏 */
    wasGameForeground = nowGame;
    if (!rising) return;                            /* 已经在游戏里时绝不再抢焦点 */
    if (GetFocus() == g_hEdit) return;
    if (!g_attached) {
        g_gameTid = GetWindowThreadProcessId(g_gameRoot, NULL);
        AttachToGame();
    }
    SetFocus(g_hEdit);
    ChatLog(L"focus recover: root=%p edit=%p", g_gameRoot, g_hEdit);
}

/* 坐标转换用的游戏主窗口必须稳定：不能拿 CaptureGameFocus 的焦点窗口，
 * 否则焦点在别的窗口/子控件时，ClientToScreen 时有时无，EDIT 会在客户区坐标
 * 和屏幕坐标之间横跳（日志里同一个 ImGui 窗口出现 920,426 和 1176,728）。 */
typedef struct {
    DWORD pid;
    HWND  excludeEdit;
    HWND  excludeMsg;
    HWND  excludePanel;
    HWND  best;
    ULONG bestArea;
} FindRootCtx;

static BOOL CALLBACK FindGameRootCb(HWND hwnd, LPARAM lp)
{
    FindRootCtx *ctx = (FindRootCtx *)lp;
    DWORD pid = 0;
    RECT rc;
    ULONG area;

    if (!IsWindowVisible(hwnd) || IsIconic(hwnd)) return TRUE;
    if (hwnd == ctx->excludeEdit || hwnd == ctx->excludeMsg || hwnd == ctx->excludePanel) return TRUE;
    if (GetWindowThreadProcessId(hwnd, &pid) == 0 || pid != ctx->pid) return TRUE;
    if (!GetWindowRect(hwnd, &rc)) return TRUE;

    area = (ULONG)((rc.right - rc.left) * (rc.bottom - rc.top));
    if (area > ctx->bestArea) {
        ctx->best = hwnd;
        ctx->bestArea = area;
    }
    return TRUE;
}

static HWND GameRootForCoords(void)
{
    static HWND cached = NULL;
    if (cached && IsWindow(cached)) return cached;

    FindRootCtx ctx;
    memset(&ctx, 0, sizeof(ctx));
    ctx.pid = GetCurrentProcessId();
    ctx.excludeEdit = g_hEdit;
    ctx.excludeMsg = g_hMsgWin;
    ctx.excludePanel = g_hPanel;
    EnumWindows(FindGameRootCb, (LPARAM)&ctx);
    cached = ctx.best ? ctx.best : g_gameRoot;
    return cached;
}

static void CaptureGameFocus(void)
{
    HWND fg = GetForegroundWindow();
    if (!fg) return;
    DWORD tid = GetWindowThreadProcessId(fg, NULL);

    GUITHREADINFO gti = {0};
    gti.cbSize = sizeof(gti);
    HWND target = fg;
    if (GetGUIThreadInfo(tid, &gti) && gti.hwndFocus)
        target = gti.hwndFocus;

    g_gameTid  = tid;
    g_gameHwnd = target;
    g_gameRoot = GetAncestor(target, GA_ROOT);
    ChatLog(L"capture: fg=%p tid=%lu hwndFocus=%p gameRoot=%p", fg, tid, target, g_gameRoot);
}

/* ========= 全部简化：只留 Ctrl+Enter toggle，无 TIMER/被动模式/F3 ========= */

/* ------------------------------------------------------------------ */
/* 翻译：Google translateHtml 接口                                      */
/* ------------------------------------------------------------------ */
static char *Utf8FromWide(const WCHAR *w)
{
    if (!w) return NULL;
    int n = WideCharToMultiByte(CP_UTF8, 0, w, -1, NULL, 0, NULL, NULL);
    if (n <= 0) return NULL;
    char *s = (char*)malloc((size_t)n);
    if (s) WideCharToMultiByte(CP_UTF8, 0, w, -1, s, n, NULL, NULL);
    return s;
}

static void WideToAscii(const WCHAR *w, char *out, int cap)
{
    int i = 0;
    for (; w[i] && i < cap - 1; ++i)
        out[i] = (w[i] < 128) ? (char)w[i] : '?';
    out[i] = 0;
}

static char *HtmlEscapeUtf8(const char *in)
{
    size_t cap = strlen(in) * 6 + 1;
    char *out = (char*)malloc(cap);
    if (!out) return NULL;
    char *o = out;
    for (const char *p = in; *p; ++p) {
        switch (*p) {
        case '&':  memcpy(o, "&amp;", 5);  o += 5; break;
        case '<':  memcpy(o, "&lt;", 4);   o += 4; break;
        case '>':  memcpy(o, "&gt;", 4);   o += 4; break;
        case '"':  memcpy(o, "&quot;", 6); o += 6; break;
        case '\'': memcpy(o, "&#39;", 5);  o += 5; break;
        default:   *o++ = *p; break;
        }
    }
    *o = 0;
    return out;
}

static char *HtmlDecodeUtf8(const char *in)
{
    char *out = (char*)malloc(strlen(in) + 1);
    if (!out) return NULL;
    char *o = out;
    const char *p = in;
    while (*p) {
        if (*p == '&') {
            if (strncmp(p, "&amp;", 5) == 0)  { *o++ = '&';  p += 5; continue; }
            if (strncmp(p, "&lt;", 4) == 0)   { *o++ = '<';  p += 4; continue; }
            if (strncmp(p, "&gt;", 4) == 0)   { *o++ = '>';  p += 4; continue; }
            if (strncmp(p, "&quot;", 6) == 0) { *o++ = '"';  p += 6; continue; }
            if (strncmp(p, "&apos;", 6) == 0) { *o++ = '\''; p += 6; continue; }
            if (strncmp(p, "&#39;", 5) == 0)  { *o++ = '\''; p += 5; continue; }
            if (strncmp(p, "&nbsp;", 6) == 0) { *o++ = ' ';  p += 6; continue; }
            if (p[1] == '#') {
                const char *q = p + 2;
                int hex = 0;
                if (*q == 'x' || *q == 'X') { hex = 1; ++q; }
                unsigned long v = 0;
                int digits = 0;
                while (digits < 6) {
                    char c = q[digits];
                    int d = -1;
                    if (c >= '0' && c <= '9') d = c - '0';
                    else if (hex && c >= 'a' && c <= 'f') d = c - 'a' + 10;
                    else if (hex && c >= 'A' && c <= 'F') d = c - 'A' + 10;
                    else break;
                    v = hex ? (v * 16 + (unsigned)d) : (v * 10 + (unsigned)d);
                    ++digits;
                }
                if (digits > 0 && q[digits] == ';' && v > 0 && v <= 0x10FFFF) {
                    unsigned cp = v;
                    if (cp < 0x80) {
                        *o++ = (char)cp;
                    } else if (cp < 0x800) {
                        *o++ = (char)(0xC0 | (cp >> 6));
                        *o++ = (char)(0x80 | (cp & 0x3F));
                    } else if (cp < 0x10000) {
                        *o++ = (char)(0xE0 | (cp >> 12));
                        *o++ = (char)(0x80 | ((cp >> 6) & 0x3F));
                        *o++ = (char)(0x80 | (cp & 0x3F));
                    } else {
                        *o++ = (char)(0xF0 | (cp >> 18));
                        *o++ = (char)(0x80 | ((cp >> 12) & 0x3F));
                        *o++ = (char)(0x80 | ((cp >> 6) & 0x3F));
                        *o++ = (char)(0x80 | (cp & 0x3F));
                    }
                    p = q + digits + 1;
                    continue;
                }
            }
        }
        *o++ = *p++;
    }
    *o = 0;
    return out;
}

static char *JsonEscapeUtf8(const char *in)
{
    size_t cap = strlen(in) * 6 + 1;
    char *out = (char*)malloc(cap);
    if (!out) return NULL;
    char *o = out;
    for (const unsigned char *p = (const unsigned char*)in; *p; ++p) {
        switch (*p) {
        case '"':  *o++ = '\\'; *o++ = '"';  break;
        case '\\': *o++ = '\\'; *o++ = '\\'; break;
        case '\b': *o++ = '\\'; *o++ = 'b';  break;
        case '\f': *o++ = '\\'; *o++ = 'f';  break;
        case '\n': *o++ = '\\'; *o++ = 'n';  break;
        case '\r': *o++ = '\\'; *o++ = 'r';  break;
        case '\t': *o++ = '\\'; *o++ = 't';  break;
        default:
            if (*p < 0x20) {
                static const char hexd[] = "0123456789abcdef";
                *o++ = '\\'; *o++ = 'u'; *o++ = '0'; *o++ = '0';
                *o++ = hexd[*p >> 4]; *o++ = hexd[*p & 0xF];
            } else {
                *o++ = (char)*p;
            }
            break;
        }
    }
    *o = 0;
    return out;
}

/* ---- MD5（百度翻译签名用，RFC1321，输出 32 位小写 hex）---- */
typedef struct { unsigned a, b, c, d; unsigned char buf[64]; unsigned long len; } MD5Ctx;
static void MD5Init(MD5Ctx *m)
{
    m->a = 0x67452301; m->b = 0xefcdab89; m->c = 0x98badcfe; m->d = 0x10325476;
    m->len = 0;
}
static void MD5Transform(unsigned *s, const unsigned char *x);
static void MD5Update(MD5Ctx *m, const unsigned char *p, size_t n)
{
    while (n) {
        size_t take = 64 - (size_t)(m->len & 63);
        if (take > n) take = n;
        memcpy(m->buf + (m->len & 63), p, take);
        m->len += (unsigned long)take; p += take; n -= take;
        if ((m->len & 63) == 0) MD5Transform(&m->a, m->buf);
    }
}
static void MD5Final(MD5Ctx *m, unsigned char out[16])
{
    unsigned long long bits = (unsigned long long)m->len * 8;
    unsigned char pad = 0x80;
    MD5Update(m, &pad, 1);
    pad = 0;
    while ((m->len & 63) != 56) MD5Update(m, &pad, 1);
    /* MD5 规范：长度字段为 8 字节小端（64 位）。之前只写了 4 字节，
     * 导致最终块没填满 64 字节，MD5Transform 不触发，结果完全错误。 */
    unsigned char lenBytes[8];
    for (int i = 0; i < 8; ++i) lenBytes[i] = (unsigned char)(bits >> (i * 8));
    MD5Update(m, lenBytes, 8);
    for (int i = 0; i < 4; ++i) {
        out[0*4 + i] = (unsigned char)(m->a >> (i * 8));
        out[1*4 + i] = (unsigned char)(m->b >> (i * 8));
        out[2*4 + i] = (unsigned char)(m->c >> (i * 8));
        out[3*4 + i] = (unsigned char)(m->d >> (i * 8));
    }
}
#define MD5_FF(a,b,c,d,x,s,ac) do { \
    (a) += (((b)&(c))|((~(b))&(d))) + (x) + (unsigned)(ac); \
    (a) = ((a)<<(s)) | ((a)>>(32-(s))); (a) += (b); } while (0)
#define MD5_GG(a,b,c,d,x,s,ac) do { \
    (a) += (((b)&(d))|((c)&(~(d)))) + (x) + (unsigned)(ac); \
    (a) = ((a)<<(s)) | ((a)>>(32-(s))); (a) += (b); } while (0)
#define MD5_HH(a,b,c,d,x,s,ac) do { \
    (a) += ((b)^(c)^(d)) + (x) + (unsigned)(ac); \
    (a) = ((a)<<(s)) | ((a)>>(32-(s))); (a) += (b); } while (0)
#define MD5_II(a,b,c,d,x,s,ac) do { \
    (a) += ((c)^((b)|(~(d)))) + (x) + (unsigned)(ac); \
    (a) = ((a)<<(s)) | ((a)>>(32-(s))); (a) += (b); } while (0)
static void MD5Transform(unsigned *s, const unsigned char *x)
{
    unsigned w[16], a = s[0], b = s[1], c = s[2], d = s[3];
    for (int i = 0; i < 16; ++i)
        w[i] = (unsigned)x[i*4] | ((unsigned)x[i*4+1]<<8) |
               ((unsigned)x[i*4+2]<<16) | ((unsigned)x[i*4+3]<<24);
    /* Round 1 */
    MD5_FF(a,b,c,d,w[0], 7,0xd76aa478); MD5_FF(d,a,b,c,w[1],12,0xe8c7b756);
    MD5_FF(c,d,a,b,w[2],17,0x242070db); MD5_FF(b,c,d,a,w[3],22,0xc1bdceee);
    MD5_FF(a,b,c,d,w[4], 7,0xf57c0faf); MD5_FF(d,a,b,c,w[5],12,0x4787c62a);
    MD5_FF(c,d,a,b,w[6],17,0xa8304613); MD5_FF(b,c,d,a,w[7],22,0xfd469501);
    MD5_FF(a,b,c,d,w[8], 7,0x698098d8); MD5_FF(d,a,b,c,w[9],12,0x8b44f7af);
    MD5_FF(c,d,a,b,w[10],17,0xffff5bb1); MD5_FF(b,c,d,a,w[11],22,0x895cd7be);
    MD5_FF(a,b,c,d,w[12], 7,0x6b901122); MD5_FF(d,a,b,c,w[13],12,0xfd987193);
    MD5_FF(c,d,a,b,w[14],17,0xa679438e); MD5_FF(b,c,d,a,w[15],22,0x49b40821);
    /* Round 2 */
    MD5_GG(a,b,c,d,w[1], 5,0xf61e2562); MD5_GG(d,a,b,c,w[6], 9,0xc040b340);
    MD5_GG(c,d,a,b,w[11],14,0x265e5a51); MD5_GG(b,c,d,a,w[0],20,0xe9b6c7aa);
    MD5_GG(a,b,c,d,w[5], 5,0xd62f105d); MD5_GG(d,a,b,c,w[10], 9,0x02441453);
    MD5_GG(c,d,a,b,w[15],14,0xd8a1e681); MD5_GG(b,c,d,a,w[4],20,0xe7d3fbc8);
    MD5_GG(a,b,c,d,w[9], 5,0x21e1cde6); MD5_GG(d,a,b,c,w[14], 9,0xc33707d6);
    MD5_GG(c,d,a,b,w[3],14,0xf4d50d87); MD5_GG(b,c,d,a,w[8],20,0x455a14ed);
    MD5_GG(a,b,c,d,w[13],5,0xa9e3e905); MD5_GG(d,a,b,c,w[2], 9,0xfcefa3f8);
    MD5_GG(c,d,a,b,w[7],14,0x676f02d9); MD5_GG(b,c,d,a,w[12],20,0x8d2a4c8a);
    /* Round 3 */
    MD5_HH(a,b,c,d,w[5], 4,0xfffa3942); MD5_HH(d,a,b,c,w[8],11,0x8771f681);
    MD5_HH(c,d,a,b,w[11],16,0x6d9d6122); MD5_HH(b,c,d,a,w[14],23,0xfde5380c);
    MD5_HH(a,b,c,d,w[1], 4,0xa4beea44); MD5_HH(d,a,b,c,w[4],11,0x4bdecfa9);
    MD5_HH(c,d,a,b,w[7],16,0xf6bb4b60); MD5_HH(b,c,d,a,w[10],23,0xbebfbc70);
    MD5_HH(a,b,c,d,w[13],4,0x289b7ec6); MD5_HH(d,a,b,c,w[0],11,0xeaa127fa);
    MD5_HH(c,d,a,b,w[3],16,0xd4ef3085); MD5_HH(b,c,d,a,w[6],23,0x04881d05);
    MD5_HH(a,b,c,d,w[9], 4,0xd9d4d039); MD5_HH(d,a,b,c,w[12],11,0xe6db99e5);
    MD5_HH(c,d,a,b,w[15],16,0x1fa27cf8); MD5_HH(b,c,d,a,w[2],23,0xc4ac5665);
    /* Round 4 */
    MD5_II(a,b,c,d,w[0], 6,0xf4292244); MD5_II(d,a,b,c,w[7],10,0x432aff97);
    MD5_II(c,d,a,b,w[14],15,0xab9423a7); MD5_II(b,c,d,a,w[5],21,0xfc93a039);
    MD5_II(a,b,c,d,w[12],6,0x655b59c3); MD5_II(d,a,b,c,w[3],10,0x8f0ccc92);
    MD5_II(c,d,a,b,w[10],15,0xffeff47d); MD5_II(b,c,d,a,w[1],21,0x85845dd1);
    MD5_II(a,b,c,d,w[8], 6,0x6fa87e4f); MD5_II(d,a,b,c,w[15],10,0xfe2ce6e0);
    MD5_II(c,d,a,b,w[6],15,0xa3014314); MD5_II(b,c,d,a,w[13],21,0x4e0811a1);
    MD5_II(a,b,c,d,w[4], 6,0xf7537e82); MD5_II(d,a,b,c,w[11],10,0xbd3af235);
    MD5_II(c,d,a,b,w[2],15,0x2ad7d2bb); MD5_II(b,c,d,a,w[9],21,0xeb86d391);
    s[0]+=a; s[1]+=b; s[2]+=c; s[3]+=d;
}
static char *Md5Hex(const char *s)
{
    static const char hx[] = "0123456789abcdef";
    MD5Ctx m; unsigned char d[16]; char *out = (char*)malloc(33);
    if (!out) return NULL;
    MD5Init(&m);
    MD5Update(&m, (const unsigned char*)s, strlen(s));
    MD5Final(&m, d);
    for (int i = 0; i < 16; ++i) { out[i*2] = hx[d[i]>>4]; out[i*2+1] = hx[d[i]&15]; }
    out[32] = 0;
    return out;
}

/* URL 编码：unreserved(A-Za-z0-9-_.~) 原样，其余转 %HH（字节用大写 hex） */
static char *UrlEncode(const char *in)
{
    static const char hx[] = "0123456789ABCDEF";
    size_t cap = strlen(in) * 3 + 1;
    char *out = (char*)malloc(cap), *o = out;
    if (!out) return NULL;
    for (const unsigned char *p = (const unsigned char*)in; *p; ++p) {
        if ((*p>='A'&&*p<='Z')||(*p>='a'&&*p<='z')||(*p>='0'&&*p<='9')||
            *p=='-'||*p=='_'||*p=='.'||*p=='~') *o++ = (char)*p;
        else { *o++='%'; *o++=hx[*p>>4]; *o++=hx[*p&15]; }
    }
    *o = 0;
    return out;
}

/* urlOverride 非空时用它代替 g_trUrlW（Microsoft 需要把语言代码放进 query）。
 * 所有调用方传入的 URL 都是 ini 里 g_trUrlW 的派生，非外部不可信输入。 */
static char *HttpPostJson(const char *body, DWORD bodyLen, const WCHAR *urlOverride)
{
    char *resp = NULL;
    HINTERNET hSession = NULL, hConnect = NULL, hRequest = NULL;
    WCHAR host[256] = L"", path[2048] = L"", extra[2048] = L"", fullPath[4096] = L"";
    URL_COMPONENTS uc = {0};
    DWORD flags = 0;
    const WCHAR *useUrl = (urlOverride && urlOverride[0]) ? urlOverride : g_trUrlW;

    uc.dwStructSize = sizeof(uc);
    uc.lpszHostName = host; uc.dwHostNameLength = 255;
    uc.lpszUrlPath = path; uc.dwUrlPathLength = 2047;
    uc.lpszExtraInfo = extra; uc.dwExtraInfoLength = 2047;
    if (!WinHttpCrackUrl(useUrl, 0, 0, &uc) || !host[0]) {
        ChatLog(L"TRANSLATE FAIL: crack url: %ls", useUrl); goto done;
    }
    if (uc.nScheme == INTERNET_SCHEME_HTTPS) flags |= WINHTTP_FLAG_SECURE;
    else if (uc.nScheme != INTERNET_SCHEME_HTTP) {
        ChatLog(L"TRANSLATE FAIL: bad scheme: %ls", useUrl); goto done;
    }
    wcscpy(fullPath, path[0] ? path : L"/");
    if (extra[0]) wcscat(fullPath, extra);

    hSession = WinHttpOpen(L"PaladinsIME/1.0",
                           WINHTTP_ACCESS_TYPE_AUTOMATIC_PROXY,
                           WINHTTP_NO_PROXY_NAME, WINHTTP_NO_PROXY_BYPASS, 0);
    if (!hSession) goto done;
    WinHttpSetTimeouts(hSession, g_trTimeoutMs, g_trTimeoutMs,
                       g_trTimeoutMs, g_trTimeoutMs);
    hConnect = WinHttpConnect(hSession, host, uc.nPort, 0);
    if (!hConnect) goto done;
    hRequest = WinHttpOpenRequest(hConnect, L"POST", fullPath,
                                  NULL, WINHTTP_NO_REFERER,
                                  WINHTTP_DEFAULT_ACCEPT_TYPES, flags);
    if (!hRequest) goto done;

    {
        /* 认证头按翻译后端分支：
         * Google translateHtml / v2 : X-Goog-API-Key
         * DeepL                     : Authorization: DeepL-Auth-Key
         * Microsoft Azure           : Ocp-Apim-Subscription-Key + Region
         * 百度                      : 无 header（签名在 body 里）
         */
        /* 注意：swprintf 在本工程 MinGW 下 %s 是窄字符串语义，会把宽字符串
         * 截成首字母（key 变 "A"），故一律用 memcpy 拼接，不用 %s。 */
        WCHAR hdrs[1536] = L"";
        WCHAR *p = hdrs;
#define APPEND_LIT(s) do { const WCHAR *_s = (s); size_t _n = wcslen(_s); \
                           memcpy(p, _s, _n * sizeof(WCHAR)); p += _n; } while (0)
#define APPEND_STR(s) do { const WCHAR *_s = (s); size_t _n = wcslen(_s); \
                           memcpy(p, _s, _n * sizeof(WCHAR)); p += _n; } while (0)
        switch (g_trProvider) {
        case TR_DEEPL:
            APPEND_LIT(L"Content-Type: application/json\r\n");
            APPEND_LIT(L"Authorization: DeepL-Auth-Key ");
            APPEND_STR(g_trKeyW);
            break;
        case TR_BAIDU:
            APPEND_LIT(L"Content-Type: application/x-www-form-urlencoded\r\n");
            break;
        case TR_MICROSOFT:
            APPEND_LIT(L"Content-Type: application/json\r\n");
            APPEND_LIT(L"Ocp-Apim-Subscription-Key: ");
            APPEND_STR(g_trKeyW);
            if (g_trRegionW[0]) {
                APPEND_LIT(L"\r\nOcp-Apim-Subscription-Region: ");
                APPEND_STR(g_trRegionW);
            }
            break;
        case TR_MSFREE:
            /* 免费内置接口：只需要 JSON Content-Type，无认证头 */
            APPEND_LIT(L"Content-Type: application/json\r\n");
            break;
        case TR_VOLCFREE:
            /* 免费内置接口：只需要 JSON Content-Type。
             * 实测加 Origin/Referer 头会导致 Internal Server Error，不能加。 */
            APPEND_LIT(L"Content-Type: application/json\r\n");
            break;
        case TR_GOOGLEV2:
            APPEND_LIT(L"Content-Type: application/json\r\n");
            APPEND_LIT(L"X-Goog-API-Key: ");
            APPEND_STR(g_trKeyW);
            break;
        default: /* TR_GOOGLE —— 与原版逐字节一致 */
            APPEND_LIT(L"Content-Type: application/json+protobuf\r\n");
            APPEND_LIT(L"X-Goog-API-Key: ");
            APPEND_STR(g_trKeyW);
            break;
        }
#undef APPEND_STR
#undef APPEND_LIT
        *p = 0;
        {
            BOOL sent = WinHttpSendRequest(hRequest, hdrs, (DWORD)-1L,
                                           (LPVOID)body, bodyLen, bodyLen, 0);
            if (!sent) goto done;
        }
    }
    if (!WinHttpReceiveResponse(hRequest, NULL)) {
        ChatLog(L"TRANSLATE FAIL: recv response (err=%lu)", GetLastError());
        goto done;
    }

    {
        DWORD status = 0, sz = sizeof(status);
        if (!WinHttpQueryHeaders(hRequest,
                WINHTTP_QUERY_STATUS_CODE | WINHTTP_QUERY_FLAG_NUMBER,
                WINHTTP_HEADER_NAME_BY_INDEX, &status, &sz,
                WINHTTP_NO_HEADER_INDEX)) {
            ChatLog(L"TRANSLATE FAIL: query status headers");
            goto done;
        }
        if (status != 200) {
            ChatLog(L"TRANSLATE FAIL: http %lu (url=%ls)", status, useUrl);
            goto done;
        }
    }

    {
        size_t cap = 16384, len = 0;
        resp = (char*)malloc(cap + 1);
        if (!resp) goto done;
        for (;;) {
            DWORD avail = 0;
            if (!WinHttpQueryDataAvailable(hRequest, &avail)) { free(resp); resp = NULL; goto done; }
            if (avail == 0) break;
            if (len + avail > cap) {
                char *nr;
                cap = (len + avail) * 2;
                nr = (char*)realloc(resp, cap + 1);
                if (!nr) { free(resp); resp = NULL; goto done; }
                resp = nr;
            }
            {
                DWORD got = 0;
                if (!WinHttpReadData(hRequest, resp + len, avail, &got)) { free(resp); resp = NULL; goto done; }
                len += got;
                if (got == 0) break;
            }
        }
        resp[len] = 0;
    }
done:
    if (hRequest) WinHttpCloseHandle(hRequest);
    if (hConnect) WinHttpCloseHandle(hConnect);
    if (hSession) WinHttpCloseHandle(hSession);
    return resp;
}

/* GET 请求（用于 Google 免费 web 接口 translate_a/single，无需 body）。
 * url 需已包含完整 query string（from/to/q 已 URL encode）。 */
static char *HttpGetJson(const WCHAR *url)
{
    char *resp = NULL;
    HINTERNET hSession = NULL, hConnect = NULL, hRequest = NULL;
    WCHAR host[256] = L"", path[2048] = L"", extra[2048] = L"", fullPath[4096] = L"";
    URL_COMPONENTS uc = {0};
    DWORD flags = 0;

    uc.dwStructSize = sizeof(uc);
    uc.lpszHostName = host; uc.dwHostNameLength = 255;
    uc.lpszUrlPath = path; uc.dwUrlPathLength = 2047;
    uc.lpszExtraInfo = extra; uc.dwExtraInfoLength = 2047;
    if (!WinHttpCrackUrl(url, 0, 0, &uc) || !host[0]) goto done;
    if (uc.nScheme == INTERNET_SCHEME_HTTPS) flags |= WINHTTP_FLAG_SECURE;
    else if (uc.nScheme != INTERNET_SCHEME_HTTP) goto done;
    wcscpy(fullPath, path[0] ? path : L"/");
    if (extra[0]) wcscat(fullPath, extra);

    hSession = WinHttpOpen(L"PaladinsIME/1.0",
                           WINHTTP_ACCESS_TYPE_AUTOMATIC_PROXY,
                           WINHTTP_NO_PROXY_NAME, WINHTTP_NO_PROXY_BYPASS, 0);
    if (!hSession) goto done;
    WinHttpSetTimeouts(hSession, g_trTimeoutMs, g_trTimeoutMs,
                       g_trTimeoutMs, g_trTimeoutMs);
    hConnect = WinHttpConnect(hSession, host, uc.nPort, 0);
    if (!hConnect) goto done;
    hRequest = WinHttpOpenRequest(hConnect, L"GET", fullPath,
                                  NULL, WINHTTP_NO_REFERER,
                                  WINHTTP_DEFAULT_ACCEPT_TYPES, flags);
    if (!hRequest) goto done;

    /* 免费 Google 接口不需要任何认证头，只加 Accept。 */
    {
        WCHAR hdrs[256] = L"Accept: application/json\r\n";
        if (!WinHttpSendRequest(hRequest, hdrs, (DWORD)-1L,
                                WINHTTP_NO_REQUEST_DATA, 0, 0, 0)) goto done;
    }
    if (!WinHttpReceiveResponse(hRequest, NULL)) goto done;

    {
        DWORD status = 0, sz = sizeof(status);
        if (!WinHttpQueryHeaders(hRequest,
                WINHTTP_QUERY_STATUS_CODE | WINHTTP_QUERY_FLAG_NUMBER,
                WINHTTP_HEADER_NAME_BY_INDEX, &status, &sz,
                WINHTTP_NO_HEADER_INDEX)) goto done;
        if (status != 200) goto done;
    }

    {
        size_t cap = 16384, len = 0;
        resp = (char*)malloc(cap + 1);
        if (!resp) goto done;
        for (;;) {
            DWORD avail = 0;
            if (!WinHttpQueryDataAvailable(hRequest, &avail)) { free(resp); resp = NULL; goto done; }
            if (avail == 0) break;
            if (len + avail > cap) {
                char *nr;
                cap = (len + avail) * 2;
                nr = (char*)realloc(resp, cap + 1);
                if (!nr) { free(resp); resp = NULL; goto done; }
                resp = nr;
            }
            {
                DWORD got = 0;
                if (!WinHttpReadData(hRequest, resp + len, avail, &got)) { free(resp); resp = NULL; goto done; }
                len += got;
                if (got == 0) break;
            }
        }
        resp[len] = 0;
    }
done:
    if (hRequest) WinHttpCloseHandle(hRequest);
    if (hConnect) WinHttpCloseHandle(hConnect);
    if (hSession) WinHttpCloseHandle(hSession);
    return resp;
}

static char *JsonFirstString(const char *resp)
{
    const char *p = strchr(resp, '[');
    if (!p) return NULL;
    ++p;
    int depth = 1;
    size_t cap = strlen(resp) + 1, len = 0;
    char *out = (char*)malloc(cap);
    if (!out) return NULL;

    while (*p && depth > 0) {
        if (*p == '"') {
            ++p;
            while (*p && *p != '"') {
                if (*p == '\\' && p[1]) {
                    ++p;
                    switch (*p) {
                    case 'n':  out[len++] = '\n'; break;
                    case 'r':  out[len++] = '\r'; break;
                    case 't':  out[len++] = '\t'; break;
                    case 'b':  out[len++] = '\b'; break;
                    case 'f':  out[len++] = '\f'; break;
                    case '/':  out[len++] = '/';  break;
                    case '\\': out[len++] = '\\'; break;
                    case '"':  out[len++] = '"';  break;
                    case 'u': {
                        unsigned cp = 0;
                        int i;
                        for (i = 0; i < 4 && p[1]; ++i) {
                            char h = *++p;
                            cp <<= 4;
                            if (h >= '0' && h <= '9')      cp |= (unsigned)(h - '0');
                            else if (h >= 'a' && h <= 'f') cp |= (unsigned)(h - 'a' + 10);
                            else if (h >= 'A' && h <= 'F') cp |= (unsigned)(h - 'A' + 10);
                        }
                        if (cp >= 0xD800 && cp <= 0xDBFF && p[1] == '\\' && p[2] == 'u') {
                            const char *save = p;
                            unsigned lo = 0;
                            p += 2;
                            for (i = 0; i < 4 && p[1]; ++i) {
                                char h = *++p;
                                lo <<= 4;
                                if (h >= '0' && h <= '9')      lo |= (unsigned)(h - '0');
                                else if (h >= 'a' && h <= 'f') lo |= (unsigned)(h - 'a' + 10);
                                else if (h >= 'A' && h <= 'F') lo |= (unsigned)(h - 'A' + 10);
                            }
                            if (lo >= 0xDC00 && lo <= 0xDFFF)
                                cp = 0x10000 + ((cp - 0xD800) << 10) + (lo - 0xDC00);
                            else
                                p = save;
                        }
                        if (cp < 0x80) {
                            out[len++] = (char)cp;
                        } else if (cp < 0x800) {
                            out[len++] = (char)(0xC0 | (cp >> 6));
                            out[len++] = (char)(0x80 | (cp & 0x3F));
                        } else if (cp < 0x10000) {
                            out[len++] = (char)(0xE0 | (cp >> 12));
                            out[len++] = (char)(0x80 | ((cp >> 6) & 0x3F));
                            out[len++] = (char)(0x80 | (cp & 0x3F));
                        } else {
                            out[len++] = (char)(0xF0 | (cp >> 18));
                            out[len++] = (char)(0x80 | ((cp >> 12) & 0x3F));
                            out[len++] = (char)(0x80 | ((cp >> 6) & 0x3F));
                            out[len++] = (char)(0x80 | (cp & 0x3F));
                        }
                        break;
                    }
                    default: out[len++] = *p; break;
                    }
                    ++p;
                } else {
                    out[len++] = *p++;
                }
            }
            if (*p == '"') { ++p; break; }
        } else if (*p == '[') { ++depth; ++p; }
        else if (*p == ']')   { --depth; ++p; }
        else ++p;
    }
    out[len] = 0;
    return out;
}

static char *NewlinesToHtmlBreaks(const char *in)
{
    size_t cap = strlen(in) * 4 + 1;
    char *out = (char*)malloc(cap), *o = out;
    const char *p = in;
    if (!out) return NULL;
    while (*p) {
        if (*p == '\r') {
            if (p[1] == '\n') ++p;
            memcpy(o, "<br>", 4); o += 4; ++p;
        } else if (*p == '\n') {
            memcpy(o, "<br>", 4); o += 4; ++p;
        } else {
            *o++ = *p++;
        }
    }
    *o = 0;
    return out;
}

static char *HtmlBreaksToNewlines(const char *in)
{
    char *out = (char*)malloc(strlen(in) + 1), *o = out;
    const char *p = in;
    if (!out) return NULL;
    while (*p) {
        if ((p[0] == '<') && (p[1] == 'b' || p[1] == 'B') &&
            (p[2] == 'r' || p[2] == 'R')) {
            const char *q = p + 3;
            while (*q == ' ' || *q == '\t') ++q;
            if (*q == '/') { ++q; while (*q == ' ' || *q == '\t') ++q; }
            if (*q == '>') { *o++ = '\n'; p = q + 1; continue; }
        }
        *o++ = *p++;
    }
    *o = 0;
    return out;
}

/* 在 JSON 里找 '"<key>"' 后第一个字符串值，做基本 \" \\ \/ \n 反转义。
 * 用于 DeepL(text) / 百度(dst) / Google v2(translatedText) 的响应解析。 */
static char *JsonKeyString(const char *json, const char *key)
{
    char pat[64];
    const char *p;
    snprintf(pat, sizeof(pat), "\"%s\"", key);
    p = strstr(json, pat);
    if (!p) return NULL;
    p = strchr(p, ':');
    if (!p) return NULL;
    ++p;
    while (*p == ' ' || *p == '\t' || *p == '\r' || *p == '\n') ++p;
    if (*p != '"') return NULL;
    ++p;
    {
        size_t cap = strlen(p) + 1;
        char *out = (char*)malloc(cap), *o = out;
        if (!out) return NULL;
        while (*p && *p != '"') {
            if (*p == '\\' && p[1]) {
                ++p;
                switch (*p) {
                case 'n': *o++ = '\n'; ++p; break;
                case 'r': *o++ = '\r'; ++p; break;
                case 't': *o++ = '\t'; ++p; break;
                case 'b': *o++ = '\b'; ++p; break;
                case 'f': *o++ = '\f'; ++p; break;
                case 'u': { /* \uXXXX → UTF-8（基本多文种平面） */
                    unsigned cp = 0;
                    for (int i = 1; i <= 4 && p[i]; ++i) {
                        cp <<= 4;
                        char h = p[i];
                        cp |= (h>='0'&&h<='9') ? (unsigned)(h-'0') :
                              (h>='a'&&h<='f') ? (unsigned)(h-'a'+10) :
                              (h>='A'&&h<='F') ? (unsigned)(h-'A'+10) : 0;
                    }
                    p += 5;
                    if (cp < 0x80) *o++ = (char)cp;
                    else if (cp < 0x800) { *o++=(char)(0xC0|(cp>>6)); *o++=(char)(0x80|(cp&0x3F)); }
                    else { *o++=(char)(0xE0|(cp>>12)); *o++=(char)(0x80|((cp>>6)&0x3F)); *o++=(char)(0x80|(cp&0x3F)); }
                    break;
                }
                default: *o++ = *p++; break;
                }
            } else {
                *o++ = *p++;
            }
        }
        *o = 0;
        return out;
    }
}

static BOOL HasCJK(const WCHAR *s)
{
    for (; *s; ++s)
        if (*s >= 0x2E80 && *s <= 0x9FFF) return TRUE;
    return FALSE;
}

/* 含西里尔字母（俄/乌/保等语言的字符范围） */
static BOOL HasCyrillic(const WCHAR *s)
{
    for (; *s; ++s)
        if ((*s >= 0x0400 && *s <= 0x04FF) || (*s >= 0x0500 && *s <= 0x052F)) return TRUE;
    return FALSE;
}

static BOOL TranslateChunkAs(const WCHAR *srcW, WCHAR *dstW, int dstCch,
                              const WCHAR *fromW, const WCHAR *toW)
{
    BOOL ok = FALSE;
    char *utf8 = NULL, *esc = NULL, *jesc = NULL, *body = NULL;
    char *resp = NULL, *joined = NULL, *dec = NULL;
    char fromA[16], toA[16];
    WCHAR fromCopy[16], toCopy[16], urlBuf[1024] = L"";
    const WCHAR *useUrl = NULL;
    BOOL hadBreaks = FALSE;
    int prov = g_trProvider;

    wcsncpy(fromCopy, fromW ? fromW : L"auto", 15); fromCopy[15] = 0;
    wcsncpy(toCopy, toW ? toW : L"zh-CN", 15); toCopy[15] = 0;
    WideToAscii(fromCopy, fromA, 16);
    WideToAscii(toCopy, toA, 16);
    /* 平台语言代码归一化：DeepL 用大写，百度中文用 zh */
    if (prov == TR_DEEPL) {
        for (char *q = fromA; *q; ++q) *q = (char)toupper((unsigned char)*q);
    }
    if (prov == TR_DEEPL) {
        for (char *q = toA; *q; ++q) *q = (char)toupper((unsigned char)*q);
        /* DeepL 简中码是 ZH，不认 zh-CN/ZH-CN；收到消息翻译默认 in_to=zh-CN，
         * 这里归一化，避免用户不改 ini 就翻译失败（tester 反馈的正是此问题）。 */
        if (_stricmp(toA, "ZH-CN") == 0 || _stricmp(toA, "ZH_CN") == 0) strcpy(toA, "ZH");
        if (_stricmp(toA, "ZH-TW") == 0 || _stricmp(toA, "ZH_TW") == 0) strcpy(toA, "ZH");
    } else if (prov == TR_BAIDU) {
        if (_stricmp(toA, "zh-CN") == 0 || _stricmp(toA, "zh_CN") == 0) strcpy(toA, "zh");
    }
    /* DeepL 自动检测：source 省略（这里用空串表示不写 source_lang） */
    if (prov == TR_DEEPL && _stricmp(fromA, "AUTO") == 0) fromA[0] = 0;
    /* Google v2 自动检测：source 省略 */
    if (prov == TR_GOOGLEV2 && _stricmp(fromA, "auto") == 0) fromA[0] = 0;
    /* Microsoft：auto 用空 sourceLanguage，中文 zh-CN 保持 */
    if (prov == TR_MICROSOFT && _stricmp(fromA, "auto") == 0) fromA[0] = 0;
    /* Microsoft Edge 免费：auto 留空（在 URL query 里 from=） */
    if (prov == TR_MSFREE && _stricmp(fromA, "auto") == 0) fromA[0] = 0;
    /* Google 免费 web：auto 用 "auto" 即可（不省略），zh-CN 保持 */
    /* Volcengine CRX 端点不支持 auto 自动检测（实测返回 not_lang 不翻译）：
     * 从文本内容判断源语言——含 CJK → zh，含西里尔字母 → ru，否则 → en。 */
    if (prov == TR_VOLCFREE && _stricmp(fromA, "auto") == 0) {
        if (HasCJK(srcW)) strcpy(fromA, "zh");
        else if (HasCyrillic(srcW)) strcpy(fromA, "ru");
        else strcpy(fromA, "en");
    }
    /* Volcengine 目标语言归一化：zh-CN → zh */
    if (prov == TR_VOLCFREE && (_stricmp(toA, "zh-CN") == 0 || _stricmp(toA, "zh_CN") == 0)) {
        strcpy(toA, "zh");
    }

    utf8 = Utf8FromWide(srcW);
    if (!utf8) goto done;
    hadBreaks = strchr(utf8, '\n') != NULL || strchr(utf8, '\r') != NULL;

    if (prov == TR_GOOGLE) {
        /* 原版：HTML escape + <br>，再 json escape */
        esc = HtmlEscapeUtf8(utf8);
        if (!esc) goto done;
        if (hadBreaks) {
            char *withBreaks = NewlinesToHtmlBreaks(esc);
            if (!withBreaks) goto done;
            free(esc); esc = withBreaks;
        }
        jesc = JsonEscapeUtf8(esc);
        if (!jesc) goto done;
        {
            size_t need = strlen(jesc) + 64;
            body = (char*)malloc(need);
            if (!body) goto done;
            snprintf(body, need, "[[[\"%s\"],\"%s\",\"%s\"],\"wt_lib\"]", jesc, fromA, toA);
        }
    } else if (prov == TR_DEEPL) {
        /* DeepL：纯文本，json escape，不要 HTML 转义/<br> */
        jesc = JsonEscapeUtf8(utf8);
        if (!jesc) goto done;
        {
            size_t need = strlen(jesc) + 128;
            char srcPart[32] = "";
            body = (char*)malloc(need);
            if (!body) goto done;
            if (fromA[0]) snprintf(srcPart, sizeof(srcPart), "\"source_lang\":\"%s\",", fromA);
            snprintf(body, need, "{\"text\":[\"%s\"],%s\"target_lang\":\"%s\"}", jesc, srcPart, toA);
        }
    } else if (prov == TR_GOOGLEV2) {
        /* Google v2：{"q":"..","source":"..","target":".."} */
        jesc = JsonEscapeUtf8(utf8);
        if (!jesc) goto done;
        {
            size_t need = strlen(jesc) + 128;
            char srcPart[32] = "";
            body = (char*)malloc(need);
            if (!body) goto done;
            if (fromA[0]) snprintf(srcPart, sizeof(srcPart), "\"source\":\"%s\",", fromA);
            snprintf(body, need, "{%s\"target\":\"%s\",\"q\":\"%s\"}", srcPart, toA, jesc);
        }
    } else if (prov == TR_BAIDU) {
        /* 百度：q=URLENCODE(text)&from=&to=&appid=&salt=&sign=MD5(appid+q_raw+salt+key)
         * 注意：签名必须用【原始文本 q_raw】，不是 URLENCODE 后的 qenc！
         * 这是百度官方文档明确要求的，之前代码用 qenc 导致 Invalid Sign (54001)。 */
        char salt[32];
        char signSrc[2048];
        char appIdA[128], keyA[128];
        char *qenc = NULL, *sign = NULL;
        snprintf(salt, sizeof(salt), "%u", (unsigned)GetTickCount());
        WideToAscii(g_trAppIdW, appIdA, sizeof(appIdA));
        WideToAscii(g_trKeyW, keyA, sizeof(keyA));
        qenc = UrlEncode(utf8);
        if (!qenc) goto done;
        /* 签名用原始 UTF-8 文本（utf8），不是 URLENCODE 后的 qenc */
        snprintf(signSrc, sizeof(signSrc), "%s%s%s%s", appIdA, utf8, salt, keyA);
        sign = Md5Hex(signSrc);
        /* 诊断：把签名源串和最终签名打到日志，定位 Invalid Sign */
        {
            WCHAR wbuf[1024];
            _snwprintf(wbuf, 1023, L"baidu signSrc=appid=%hs|q=%hs|salt=%hs|key=%hs -> sign=%hs",
                       appIdA, utf8, salt, keyA, sign ? sign : "(null)");
            ChatLog(wbuf);
        }
        if (!sign) { free(qenc); goto done; }
        {
            size_t need = strlen(qenc) + strlen(appIdA) + strlen(salt) + strlen(sign) + 96;
            body = (char*)malloc(need);
            if (!body) { free(sign); free(qenc); goto done; }
            snprintf(body, need,
                     "q=%s&from=%s&to=%s&appid=%s&salt=%s&sign=%s",
                     qenc, fromA, toA, appIdA, salt, sign);
        }
        free(sign);
        free(qenc);
    } else if (prov == TR_MICROSOFT) {
        /* Microsoft Azure：body=[{"Text":"..."}]，语言代码在 URL query。
         * 例：?api-version=3.0&from=en&to=zh-CN （from 省略则自动检测） */
        jesc = JsonEscapeUtf8(utf8);
        if (!jesc) goto done;
        {
            size_t need = strlen(jesc) + 48;
            body = (char*)malloc(need);
            if (!body) goto done;
            snprintf(body, need, "[{\"Text\":\"%s\"}]", jesc);
        }
        /* fromA/toA/g_trUrlW 都是宽串；swprintf 的 %s 在此 MinGW 下是窄语义，
         * 会截断宽串，故用 memcpy 拼接。 */
        {
            WCHAR fromW[16], toW[16];
            WCHAR *q = urlBuf;
            size_t n;
            MultiByteToWideChar(CP_ACP, 0, fromA, -1, fromW, 16);
            MultiByteToWideChar(CP_ACP, 0, toA, -1, toW, 16);
#define URL_APPEND(s) do { const WCHAR *_s = (s); n = wcslen(_s); \
                           memcpy(q, _s, n * sizeof(WCHAR)); q += n; } while (0)
            URL_APPEND(g_trUrlW);
            URL_APPEND(L"?api-version=3.0&");
            if (fromA[0]) { URL_APPEND(L"from="); URL_APPEND(fromW); URL_APPEND(L"&"); }
            URL_APPEND(L"to="); URL_APPEND(toW);
#undef URL_APPEND
            *q = 0;
        }
        useUrl = urlBuf;
    } else if (prov == TR_MSFREE) {
        /* Microsoft Edge 免费端点（无需 key）：
         * POST https://edge.microsoft.com/translate/translatetext?from=&to=&isEnterpriseClient=false
         * Body = 纯字符串数组 ["文本"]，Content-Type: application/json
         * from 留空表示自动检测。 */
        jesc = JsonEscapeUtf8(utf8);
        if (!jesc) goto done;
        {
            size_t need = strlen(jesc) + 32;
            body = (char*)malloc(need);
            if (!body) goto done;
            snprintf(body, need, "[\"%s\"]", jesc);
        }
        {
            WCHAR *q = urlBuf;
            size_t n;
            WCHAR fromW[16] = L"", toW[16] = L"";
            /* from=auto 时留空字符串 */
            if (_stricmp(fromA, "auto") != 0)
                MultiByteToWideChar(CP_ACP, 0, fromA, -1, fromW, 16);
            MultiByteToWideChar(CP_ACP, 0, toA, -1, toW, 16);
#define URL_APPEND(s) do { const WCHAR *_s = (s); n = wcslen(_s); \
                           memcpy(q, _s, n * sizeof(WCHAR)); q += n; } while (0)
            URL_APPEND(L"https://edge.microsoft.com/translate/translatetext?from=");
            URL_APPEND(fromW);
            URL_APPEND(L"&to=");
            URL_APPEND(toW);
            URL_APPEND(L"&isEnterpriseClient=false");
#undef URL_APPEND
            *q = 0;
        }
        useUrl = urlBuf;
    } else if (prov == TR_VOLCFREE) {
        /* Volcengine CRX 免费端点（无需 key）：
         * POST https://translate.volcengine.com/crx/translate/v1/
         * Body = {"source_language":"auto","target_language":"en","text":"..."}
         * 注意：末尾必须有斜杠，否则 307 重定向到带斜杠的地址，WinHTTP 不跟随。 */
        jesc = JsonEscapeUtf8(utf8);
        if (!jesc) goto done;
        {
            size_t need = strlen(jesc) + 128;
            body = (char*)malloc(need);
            if (!body) goto done;
            snprintf(body, need,
                     "{\"source_language\":\"%s\",\"target_language\":\"%s\",\"text\":\"%s\"}",
                     fromA, toA, jesc);
        }
        useUrl = (WCHAR*)L"https://translate.volcengine.com/crx/translate/v1/";
    } else if (prov == TR_GOOGLEFREE) {
        /* Google 免费 web 接口（无需 key）：
         * GET https://translate.googleapis.com/translate_a/single
         *       ?client=gtx&dt=t&dj=1&ie=UTF-8&sl={from}&tl={to}&q={text}
         * 走 GET，不走 body/HttpPostJson。
         * 注意：此接口在国内网络受限，用户自行评估。 */
        char *qenc = UrlEncode(utf8);
        if (!qenc) goto done;
        {
            WCHAR urlW[1024];
            char urlA[1024];
            snprintf(urlA, sizeof(urlA),
                     "https://translate.googleapis.com/translate_a/single?client=gtx&dt=t&dj=1&ie=UTF-8&sl=%s&tl=%s&q=%s",
                     fromA, toA, qenc);
            MultiByteToWideChar(CP_UTF8, 0, urlA, -1, urlW, 1024);
            resp = HttpGetJson(urlW);
            free(qenc);
            if (!resp) goto done;
            /* 响应是 {"sentences":[{"trans":"译文"},...,"src":"en"...]} */
            joined = JsonKeyString(resp, "trans");
            if (!joined || !joined[0]) goto done;
            goto parsed;   /* 跳过下面的 POST 路径与通用解析 */
        }
    }

    resp = HttpPostJson(body, (DWORD)strlen(body), useUrl);
    if (!resp) goto done;

    if (prov == TR_GOOGLE) {
        joined = JsonFirstString(resp);
    } else if (prov == TR_DEEPL) {
        joined = JsonKeyString(resp, "text");
    } else if (prov == TR_BAIDU) {
        joined = JsonKeyString(resp, "dst");
    } else if (prov == TR_MICROSOFT) {
        joined = JsonKeyString(resp, "text");   /* [{"translations":[{"text":"..."}]}] */
    } else if (prov == TR_MSFREE) {
        /* 响应是 [{"translations":[{"text":"...","to":"en"}]}] */
        joined = JsonKeyString(resp, "text");
    } else if (prov == TR_VOLCFREE) {
        /* 响应是 {"translation":"译文"} 或 {"data":{"translation":"..."}}；
         * 先找 translation key，找不到退而求其次找 text。 */
        joined = JsonKeyString(resp, "translation");
        if (!joined) joined = JsonKeyString(resp, "text");
    } else { /* TR_GOOGLEV2 */
        joined = JsonKeyString(resp, "translatedText");
    }
parsed:
    if (!joined || !joined[0]) goto done;

    /* Google 原版返回 HTML 实体，需反转义；其它平台返回纯文本，HtmlDecode 无副作用 */
    dec = HtmlDecodeUtf8(joined);
    if (!dec) goto done;
    if (prov == TR_GOOGLE && hadBreaks) {
        char *withNewlines = HtmlBreaksToNewlines(dec);
        if (!withNewlines) goto done;
        free(dec); dec = withNewlines;
    }

    if (MultiByteToWideChar(CP_UTF8, 0, dec, -1, dstW, dstCch) > 0)
        ok = TRUE;

done:
    if (!ok) {
        /* 把响应前 200 字节写日志，方便定位百度/Google 等 API 返回的错误码 */
        if (resp) {
            char snippet[256];
            int n = (int)strlen(resp);
            if (n > 200) n = 200;
            memcpy(snippet, resp, n); snippet[n] = 0;
            /* 转 UTF-8 为宽字符写日志 */
            WCHAR ws[512];
            MultiByteToWideChar(CP_UTF8, 0, snippet, -1, ws, 511);
            ChatLog(L"TRANSLATE FAIL: provider=%d resp=%ls", prov, ws);
        } else {
            ChatLog(L"TRANSLATE FAIL: provider=%d (no resp)", prov);
        }
    } else {
        ChatLog(L"TRANSLATE OK: provider=%d -> %ls", prov, dstW);
    }
    free(utf8); free(esc); free(jesc); free(body);
    free(resp); free(joined); free(dec);
    return ok;
}

static BOOL IsAsciiLetter(WCHAR c)
{
    return (c >= L'a' && c <= L'z') || (c >= L'A' && c <= L'Z');
}

static BOOL HasAsciiLetter(const WCHAR *s)
{
    for (; *s; ++s)
        if (IsAsciiLetter(*s)) return TRUE;
    return FALSE;
}

/* 多语言门槛：需要翻译的条件是 —— 含 CJK、含西里尔字母、或非纯 ASCII（含其他非英语言） */
static BOOL NeedsInputTranslation(const WCHAR *src)
{
    if (!src || !src[0]) return FALSE;
    if (wcslen(src) < 2) return FALSE;
    if (wcsstr(src, L"http://") || wcsstr(src, L"https://")) return FALSE;
    /* 含 CJK（中/日/韩）、含西里尔字母（俄/乌等）、或非纯 ASCII 字母 → 需要翻译 */
    if (HasCJK(src)) return TRUE;
    if (HasCyrillic(src)) return TRUE;
    /* 纯拉丁字母但含重音/其他 Unicode 字符（法语 é、德语 ä 等）也翻 */
    for (const WCHAR *p = src; *p; ++p)
        if (*p > 127) return TRUE;
    return FALSE;
}

static BOOL TranslateTextAs(const WCHAR *srcW, WCHAR *dstW, int dstCch,
                            const WCHAR *fromW, const WCHAR *toW)
{
    size_t srcLen, used = 0;
    WCHAR *line = NULL, *part = NULL;
    const WCHAR *p = srcW;
    BOOL ok = FALSE, first = TRUE;

    if (!srcW || !dstW || dstCch <= 0) return FALSE;
    srcLen = wcslen(srcW);
    line = (WCHAR*)malloc((srcLen + 1) * sizeof(WCHAR));
    part = (WCHAR*)malloc((size_t)dstCch * sizeof(WCHAR));
    if (!line || !part) goto done;
    dstW[0] = 0;
    ok = TRUE;

    for (;;) {
        const WCHAR *e = p;
        size_t n, partLen;
        while (*e && *e != L'\n' && *e != L'\r') ++e;
        n = (size_t)(e - p);
        memcpy(line, p, n * sizeof(WCHAR));
        line[n] = 0;
        part[0] = 0;

        if (n) {
            ok = TranslateChunkAs(line, part, dstCch, fromW, toW);
        }
        if (!ok) break;

        if (!first) {
            if (used + 1 >= (size_t)dstCch) goto overflow;
            dstW[used++] = L'\n';
        }
        partLen = wcslen(part);
        if (used + partLen >= (size_t)dstCch) goto overflow;
        memcpy(dstW + used, part, partLen * sizeof(WCHAR));
        used += partLen;
        dstW[used] = 0;
        first = FALSE;

        if (!*e) break;
        if (*e == L'\r' && e[1] == L'\n') ++e;
        p = e + 1;
    }
    goto done;

overflow:
    dstW[0] = 0;
    ok = FALSE;
done:
    free(line);
    free(part);
    return ok;
}

static BOOL TranslateText(const WCHAR *srcW, WCHAR *dstW, int dstCch)
{
    return TranslateTextAs(srcW, dstW, dstCch, g_trFromW, g_trToW);
}

typedef struct {
    DWORD  gen;
    WCHAR *src;
} TrJob;

static DWORD WINAPI TranslateThread(LPVOID arg)
{
    TrJob *job = (TrJob*)arg;
    WCHAR dst[4096];
    dst[0] = 0;
    BOOL ok = TranslateText(job->src, dst, 4095);

    EnterCriticalSection(&g_trLock);
    g_trBusy = FALSE;
    g_doneOk = (ok && dst[0]) ? TRUE : FALSE;
    if (g_doneOk && job->gen == g_gen && !g_stop) {
        wcsncpy(g_dstText, dst, 4095);      g_dstText[4095] = 0;
        /* g_srcText 存完整字符串（命令前缀 + body），这样 Tab 还原能还原前缀 */
        if (g_trPrefix[0]) {
            _snwprintf(g_srcText, 4096, L"%ls%ls", g_trPrefix, job->src);
        } else {
            wcsncpy(g_srcText, job->src, 4095); g_srcText[4095] = 0;
        }
        g_doneGen = job->gen;
    } else {
        g_doneGen = 0;
    }
    LeaveCriticalSection(&g_trLock);

    if (g_hPanel) PostMessageW(g_hPanel, WM_APP_TRDONE, 0, 0);

    free(job->src);
    free(job);
    return 0;
}

static BOOL StartTranslation(const WCHAR *src)
{
    if (!src || !src[0] || g_trBusy) return FALSE;

    TrJob *job = (TrJob*)malloc(sizeof(TrJob));
    if (!job) return FALSE;
    job->src = _wcsdup(src);
    if (!job->src) { free(job); return FALSE; }
    job->gen = g_gen;

    EnterCriticalSection(&g_trLock);
    g_trBusy = TRUE;
    LeaveCriticalSection(&g_trLock);

    HANDLE h = CreateThread(NULL, 0, TranslateThread, job, 0, NULL);
    if (!h) {
        EnterCriticalSection(&g_trLock);
        g_trBusy = FALSE;
        LeaveCriticalSection(&g_trLock);
        free(job->src);
        free(job);
        return FALSE;
    }
    CloseHandle(h);
    InvalidatePanel();
    return TRUE;
}

/* ------------------------------------------------------------------ */
/* 私聊好友缓存                                                         */
/* ------------------------------------------------------------------ */
/* 私聊好友缓存 */
static void UpdateWhisperCombo(void)
{
    if (!g_hCombo) return;
    SendMessageW(g_hCombo, CB_RESETCONTENT, 0, 0);
    for (int i = 0; i < g_whisperRecentCount; ++i)
        SendMessageW(g_hCombo, CB_ADDSTRING, 0, (LPARAM)g_whisperRecent[i]);
    /* 同步当前选中（不闪烁：用 NoRedraw） */
    if (g_replyTo[0]) {
        int idx = SendMessageW(g_hCombo, CB_FINDSTRINGEXACT, -1, (LPARAM)g_replyTo);
        if (idx != CB_ERR) SendMessageW(g_hCombo, CB_SETCURSEL, idx, 0);
    }
}

static void AddWhisperRecent(const WCHAR *name)
{
    int i;
    if (!name || !name[0]) return;
    /* 过滤自己：不要把自己加进私聊对方下拉 */
    if (g_ownName[0] && wcscmp(g_ownName, name) == 0) return;

    /* 去重：已有则挪到顶部 */
    for (i = 0; i < g_whisperRecentCount; ++i) {
        if (wcscmp(g_whisperRecent[i], name) == 0) {
            if (i == 0) return;   /* 已经在顶，Combo 也已正确 */
            WCHAR tmp[MAX_REPLY];
            wcsncpy(tmp, g_whisperRecent[i], MAX_REPLY - 1); tmp[MAX_REPLY - 1] = 0;
            for (int j = i; j > 0; --j)
                wcsncpy(g_whisperRecent[j], g_whisperRecent[j - 1], MAX_REPLY);
            wcsncpy(g_whisperRecent[0], tmp, MAX_REPLY);
            /* Combo：增量挪 —— DeleteString + InsertString 到 0 */
            if (g_hCombo) {
                int idx = SendMessageW(g_hCombo, CB_FINDSTRINGEXACT, -1, (LPARAM)name);
                if (idx != CB_ERR && idx != 0) {
                    SendMessageW(g_hCombo, CB_DELETESTRING, idx, 0);
                    SendMessageW(g_hCombo, CB_INSERTSTRING, 0, (LPARAM)name);
                }
            }
            return;
        }
    }

    /* 新名字：插入首位 */
    if (g_whisperRecentCount >= MAX_WHISPER_RECENT) {
        /* 满了：整体后移腾出首位，丢弃末尾 */
        for (int j = MAX_WHISPER_RECENT - 1; j > 0; --j)
            wcsncpy(g_whisperRecent[j], g_whisperRecent[j - 1], MAX_REPLY);
    } else {
        for (int j = g_whisperRecentCount; j > 0; --j)
            wcsncpy(g_whisperRecent[j], g_whisperRecent[j - 1], MAX_REPLY);
        ++g_whisperRecentCount;
    }
    wcsncpy(g_whisperRecent[0], name, MAX_REPLY - 1);
    g_whisperRecent[0][MAX_REPLY - 1] = 0;

    /* Combo：增量插入到 0 位；如果超 MAX 则删除末尾 */
    if (g_hCombo) {
        SendMessageW(g_hCombo, WM_SETREDRAW, FALSE, 0);  /* 防闪烁 */
        SendMessageW(g_hCombo, CB_INSERTSTRING, 0, (LPARAM)name);
        int count = (int)SendMessageW(g_hCombo, CB_GETCOUNT, 0, 0);
        while (count > MAX_WHISPER_RECENT) {
            SendMessageW(g_hCombo, CB_DELETESTRING, count - 1, 0);
            --count;
        }
        SendMessageW(g_hCombo, WM_SETREDRAW, TRUE, 0);
        InvalidateRect(g_hCombo, NULL, TRUE);
    }
}

/* ------------------------------------------------------------------ */
/* 消息模型：Tab 子数组的 Ring 逻辑                                     */
/* ------------------------------------------------------------------ */
static Msg *TabAt(int tab, int i)
{
    TabBuf *b = &g_tabs[tab];
    return &b->msgs[(b->head + i) % MSG_PER_TAB];
}

static BOOL IsNoiseText(const WCHAR *s)
{
    return _wcsnicmp(s, L"Type /r ", 8) == 0 ||
           _wcsnicmp(s, L"Type /w ", 8) == 0 ||
           _wcsnicmp(s, L"You are now ", 12) == 0;
}

static BOOL NeedTranslation(const WCHAR *s)
{
    if (!s || !s[0]) return FALSE;
    if (wcslen(s) < 3) return FALSE;
    if (HasCJK(s)) return FALSE;            // 含中文 → 已是中文，不翻
    if (wcsstr(s, L"http://") || wcsstr(s, L"https://")) return FALSE;
    // 含 ASCII 字母（英文等拉丁语言）或西里尔字母（俄语等）→ 需要翻译
    if (HasAsciiLetter(s)) return TRUE;
    if (HasCyrillic(s)) return TRUE;
    // 其他非 ASCII 字符（法语 é、德语 ä 等）也翻
    for (const WCHAR *p = s; *p; ++p)
        if (*p > 127) return TRUE;
    return FALSE;
}

static BOOL AcceptLine(const ChatLine *l, int tab)
{
    if (!l->text[0]) return FALSE;
    if (tab == TAB_WHISPER && IsNoiseText(l->text)) return FALSE;
    return TRUE;
}

static void AppendToTab(int tab, const ChatLine *l)
{
    TabBuf *b = &g_tabs[tab];
    Msg *m;

    if (!AcceptLine(l, tab)) return;

    EnterCriticalSection(&g_msgLock);
    if (b->count == MSG_PER_TAB) {
        b->head = (b->head + 1) % MSG_PER_TAB;
        --b->count;
    }
    m = &b->msgs[(b->head + b->count) % MSG_PER_TAB];
    m->id = l->seq;
    m->ch = l->channel;
    m->out = l->out;
    wcsncpy(m->sender, l->sender, 63); m->sender[63] = 0;
    wcsncpy(m->target, l->target, 63); m->target[63] = 0;
    wcsncpy(m->text, l->text, 511);    m->text[511] = 0;
    m->tr[0] = 0;
    m->trState = (g_trInEnabled && NeedTranslation(l->text)) ? 0 : 3;
    ++b->count;
    if (l->seq > b->lastId) b->lastId = l->seq;

    /* 未读计数：只给非当前 Tab 累加 */
    if (tab != g_curTab) ++b->unread;

    LeaveCriticalSection(&g_msgLock);
}

static void AppendMsg(const ChatLine *l)
{
    int tab = TabForChannel(l->channel, l->out, l->target);
    AppendToTab(tab, l);

    /* 学习本机玩家名：从自己发出的消息里推断（sender 或 target 中必有一个是自己） */
    if (l->out && !g_ownName[0]) {
        if (l->sender[0]) {
            wcsncpy(g_ownName, l->sender, 63);
            g_ownName[63] = 0;
        } else if (l->target[0]) {
            wcsncpy(g_ownName, l->target, 63);
            g_ownName[63] = 0;
        }
    }

    /* 私聊：对方名字进缓存，且更新默认回复对象 */
    if (l->channel != ChatChannelWhisper()) return;

    if (l->out && l->target[0]) {
        /* 自己发出 → target=对方 */
        AddWhisperRecent(l->target);
        wcsncpy(g_replyTo, l->target, MAX_REPLY - 1);
        g_replyTo[MAX_REPLY - 1] = 0;
    } else if (!l->out && l->sender[0]) {
        /* 收到 → sender=对方 */
        AddWhisperRecent(l->sender);
        wcsncpy(g_replyTo, l->sender, MAX_REPLY - 1);
        g_replyTo[MAX_REPLY - 1] = 0;
    }
}

static void PullChatLines(void)
{
    ChatLine lines[16];
    DWORD last = g_lastSeq;
    int got = ChatReadSince(g_lastSeq, lines, 16, &last);

    g_lastSeq = last;
    for (int i = 0; i < got; ++i) AppendMsg(&lines[i]);

    if (got == 16 && g_hPanel)
        PostMessageW(g_hPanel, WM_APP_CHATLINE, 0, 0);
    if (got > 0) {
        if ((g_active || g_luaUi) && g_chatTrEvt) SetEvent(g_chatTrEvt);
        InvalidatePanel();
        /* 简化版：新消息来了只重绘，不自动 ShowWindow。Ctrl+Enter 才显隐。 */
        PublishSnapshot();
    }
}

/* 打开窗口时只翻各 Tab 最近 24 条 */
static void ScheduleChatTranslations(void)
{
    if (!g_trInEnabled) return;
    EnterCriticalSection(&g_msgLock);
    for (int t = 0; t < TAB_COUNT; ++t) {
        TabBuf *b = &g_tabs[t];
        int start = (b->count > 24) ? b->count - 24 : 0;
        for (int i = 0; i < b->count; ++i) {
            Msg *m = TabAt(t, i);
            if (i < start && m->trState == 0) m->trState = 3;
        }
    }
    LeaveCriticalSection(&g_msgLock);
    if (g_chatTrEvt) SetEvent(g_chatTrEvt);
}

static DWORD WINAPI ChatTranslateThread(LPVOID arg)
{
    (void)arg;
    while (!g_chatTrStop) {
        WaitForSingleObject(g_chatTrEvt, 400);
        if (g_chatTrStop) break;

        for (;;) {
            WCHAR src[512];
            DWORD id = 0;
            BOOL found = FALSE;

            if (!(g_active || g_luaUi) || !g_trInEnabled) break;

            EnterCriticalSection(&g_msgLock);
            for (int t = 0; t < TAB_COUNT; ++t) {
                TabBuf *b = &g_tabs[t];
                for (int i = b->count - 1; i >= 0; --i) {
                    Msg *m = TabAt(t, i);
                    if (m->trState != 0) continue;
                    if (!NeedTranslation(m->text)) { m->trState = 3; continue; }
                    m->trState = 1;
                    id = m->id;
                    wcsncpy(src, m->text, 511); src[511] = 0;
                    found = TRUE;
                    break;
                }
                if (found) break;
            }
            LeaveCriticalSection(&g_msgLock);

            if (!found) break;

            {
                WCHAR dst[512];
                BOOL ok;
                dst[0] = 0;
                ok = TranslateTextAs(src, dst, 512, g_trInFromW, g_trInToW);

                EnterCriticalSection(&g_msgLock);
                for (int t = 0; t < TAB_COUNT; ++t) {
                    TabBuf *b = &g_tabs[t];
                    for (int i = b->count - 1; i >= 0; --i) {
                        Msg *m = TabAt(t, i);
                        if (m->id != id) continue;
                        if (ok && dst[0] && wcscmp(dst, src) != 0) {
                            wcsncpy(m->tr, dst, 511); m->tr[511] = 0;
                            m->trState = 2;
                        } else {
                            m->trState = 3;
                        }
                        b->dirty = TRUE;
                        break;
                    }
                }
                LeaveCriticalSection(&g_msgLock);
            }

            if (g_hPanel) PostMessageW(g_hPanel, WM_APP_CHATTR, 0, 0);
            PublishSnapshot();
            Sleep(120);
        }
    }
    return 0;
}

/* ------------------------------------------------------------------ */
/* 绘制                                                                */
/* ------------------------------------------------------------------ */
static void SetStatus(const WCHAR *fmt, ...)
{
    va_list ap;
    va_start(ap, fmt);
    _vsnwprintf(g_status, 160, fmt, ap);
    va_end(ap);
    g_status[159] = 0;
    InvalidatePanel();
}

static COLORREF ChannelColor(int ch)
{
    switch (ch) {
    case 0: case 1: case 2: return RGB(255, 205, 120);
    case 3:                 return RGB(90, 170, 255);
    case 4: case 5:         return RGB(120, 220, 140);
    case 6:                 return RGB(200, 140, 255);
    case 7: case 8: case 9: return RGB(150, 150, 150);
    default:                return RGB(150, 150, 150);
    }
}

static const WCHAR *ChannelLabel(int ch)
{
    switch (ch) {
    case 0: case 1: case 2: return L"公开";
    case 3:                 return L"队伍";
    case 4: case 5:         return L"派对";
    case 6:                 return L"私聊";
    case 7: case 8: case 9: return L"系统";
    default:                return L"其他";
    }
}

typedef struct {
    int   ch;
    int   out;
    BOOL  hasTr;
    WCHAR head[200];
    WCHAR body[512];
    WCHAR orig[512];
} MsgView;

static void FormatHeader(int ch, int out, const WCHAR *sender, const WCHAR *target,
                         WCHAR *buf, int cap)
{
    const WCHAR *cn = ChannelLabel(ch);
    if (ch == ChatChannelWhisper()) {
        if (out)
            _snwprintf(buf, cap, L"%ls · 我 → %ls", cn, target[0] ? target : L"?");
        else
            _snwprintf(buf, cap, L"%ls · %ls", cn, sender[0] ? sender : L"?");
    } else {
        _snwprintf(buf, cap, L"%ls · %ls", cn, out ? L"我" : (sender[0] ? sender : L"?"));
    }
    buf[cap - 1] = 0;
}

static BOOL MakeView(int tab, int i, MsgView *v)
{
    BOOL ok = FALSE;
    EnterCriticalSection(&g_msgLock);
    {
        TabBuf *b = &g_tabs[tab];
        if (i >= 0 && i < b->count) {
            Msg *m = TabAt(tab, i);
            v->ch = m->ch;
            v->out = m->out;
            FormatHeader(m->ch, m->out, m->sender, m->target, v->head, 200);
            v->hasTr = (m->trState == 2 && m->tr[0] && wcscmp(m->tr, m->text) != 0);
            wcsncpy(v->body, v->hasTr ? m->tr : m->text, 511); v->body[511] = 0;
            if (v->hasTr) { wcsncpy(v->orig, m->text, 511); v->orig[511] = 0; }
            else v->orig[0] = 0;
            ok = TRUE;
        }
    }
    LeaveCriticalSection(&g_msgLock);
    return ok;
}

static int TextHeight(HDC hdc, const WCHAR *s, int width)
{
    RECT r = {0, 0, width, 0};
    DrawTextW(hdc, s, -1, &r, DT_CALCRECT | DT_WORDBREAK | DT_NOPREFIX | DT_LEFT);
    int h = r.bottom - r.top;
    return h > 0 ? h : 0;
}

static int DrawMsgBlock(HDC hdc, const MsgView *v, int x, int y, int w,
                        BOOL draw, int lineH)
{
    int bodyH = TextHeight(hdc, v->body, w);
    int origH = v->hasTr ? TextHeight(hdc, v->orig, w) : 0;
    int h = lineH + bodyH + origH + 4;

    if (draw) {
        SetBkMode(hdc, TRANSPARENT);  /* 所有文字背景透明 */

        RECT bar = {x, y + 1, x + 3, y + h - 1};
        HBRUSH br = CreateSolidBrush(ChannelColor(v->ch));
        FillRect(hdc, &bar, br);
        DeleteObject(br);

        int tx = x + 9;
        RECT hr = {tx, y, tx + w, y + lineH};
        SetTextColor(hdc, RGB(210, 225, 240));  /* 发送者/频道标签：稍暗白 */
        DrawTextW(hdc, v->head, -1, &hr,
                  DT_LEFT | DT_TOP | DT_SINGLELINE | DT_END_ELLIPSIS | DT_NOPREFIX);

        int ty = y + lineH;
        RECT brc = {tx, ty, tx + w, ty + bodyH};
        SetTextColor(hdc, RGB(255, 255, 255));  /* 聊天内容：纯白 */
        DrawTextW(hdc, v->body, -1, &brc,
                  DT_LEFT | DT_TOP | DT_WORDBREAK | DT_NOPREFIX);

        if (v->hasTr) {
            ty += bodyH;
            RECT orc = {tx, ty, tx + w, ty + origH};
            SetTextColor(hdc, RGB(180, 200, 220));  /* 译文：浅灰白（和原文区分） */
            DrawTextW(hdc, v->orig, -1, &orc,
                      DT_LEFT | DT_TOP | DT_WORDBREAK | DT_NOPREFIX);
        }
    }
    return h;
}

static void PaintPanel(HWND hwnd, HDC hdc)
{
    RECT rc;
    GetClientRect(hwnd, &rc);
    int W = rc.right, H = rc.bottom;

    /* 背景已由 WM_PAINT 的 DIB Section 逐像素 alpha 处理
     * PaintPanel 只画边框/Tab/文字等前景元素 */

    /* 边框 100% 不透明（DIB alpha=255 保留） */
    COLORREF bd = g_trBusy ? COL_PANEL_BUSY
                : (g_showingTr ? COL_PANEL_TR : COL_PANEL_BD);
    HPEN pen = CreatePen(PS_SOLID, 2, bd);
    HGDIOBJ op = SelectObject(hdc, pen);
    HGDIOBJ ob = SelectObject(hdc, GetStockObject(NULL_BRUSH));
    Rectangle(hdc, 1, 1, W - 1, H - 1);
    SelectObject(hdc, op);
    SelectObject(hdc, ob);
    DeleteObject(pen);

    /* ===== 顶部 Tab（半梯形堆叠 + 选中态底部亮条） ===== */
    HFONT oldFont = (HFONT)SelectObject(hdc, g_fontTitle);
    {
        int t, gap = 2;
        int availW = W - 2 * PANEL_PAD;
        int eachW, xcur;
        int tabTop = 4, tabH = 26;

        /* 标题文字 */
        {
            SIZE sz;
            GetTextExtentPoint32W(hdc, L"聊天", 2, &sz);
            RECT tr = {PANEL_PAD, tabTop + 2, PANEL_PAD + sz.cx + 8, tabTop + tabH - 2};
            SetTextColor(hdc, COL_ACCENT);
            SetBkMode(hdc, TRANSPARENT);
            DrawTextW(hdc, L"聊天", -1, &tr,
                      DT_LEFT | DT_TOP | DT_SINGLELINE | DT_NOPREFIX);
            xcur = tr.right + 8;
        }

        /* Tab 梯形：按 label 实际宽度 + padding 算 eachW；
         * 空间够 5 个画 5 个，不够画 4 个，极端狭窄（<4 字宽×40）全隐藏 */
        int totalLabelW = 0;
        int labelPad = 18;   /* 左右各 9px padding */
        for (t = 0; t < TAB_COUNT; ++t) {
            const WCHAR *lab = TabLabel(t);
            int lw = 0;
            for (const WCHAR *p = lab; *p; ++p) lw += 11;   /* 粗略估算：每字 11px */
            totalLabelW += lw + labelPad;
        }
        int budgetLeft = (availW - (xcur - PANEL_PAD));
        eachW = 0;
        int visibleTabs = TAB_COUNT;

        if (budgetLeft >= totalLabelW + (TAB_COUNT - 1) * gap) {
            /* 空间够 5 个，按 label 实际宽度均匀分配 */
            eachW = (budgetLeft - (TAB_COUNT - 1) * gap) / TAB_COUNT;
        } else if (budgetLeft >= (totalLabelW - (11 + labelPad)) + 4 * gap) {
            /* 够 4 个，隐藏 TAB_ALL */
            visibleTabs = 4;
            eachW = (budgetLeft - 3 * gap) / 4;
        } else {
            /* 极端窄：完全隐藏 Tab 梯形 */
            eachW = 0;
        }

        if (eachW < 35) eachW = 35;   /* 最小 35px：11px 中文字 + padding */
        if (visibleTabs < TAB_COUNT && g_curTab == TAB_ALL) {
            /* TAB_ALL 被隐藏了，但仍然可以显示综合消息（只是看不到 label） */
        }

        /* 必须清零：下面循环用 g_tabCount++ 逐个写 g_tabRects。
         * 原来直接赋 visibleTabs，导致 g_tabRects[0..] 从未被填、还越界写到 [5..]，
         * 点击命中只能走错误 fallback → resize 后标签点击明显偏移。 */
        g_tabCount = 0;
        for (t = 0; t < visibleTabs; ++t) {
            BOOL sel = (g_curTab == t);
            const WCHAR *label = TabLabel(t);
            int unread = g_tabs[t].unread;
            int cw = eachW;
            int tl = xcur, tr = xcur + cw, tt = tabTop, tb = tabTop + tabH;
            RECT cr = {tl, tt, tr, tb};

            /* 半梯形：底边比顶边宽 8px（左右各 4px），底边对齐 tab bottom */
            int sl = tl + 4, sr = tr - 4;

            POINT pts[4];
            pts[0].x = sl;   pts[0].y = tt;
            pts[1].x = sr;   pts[1].y = tt;
            pts[2].x = tr;   pts[2].y = tb;
            pts[3].x = tl;   pts[3].y = tb;

            COLORREF bg = sel ? RGB(45, 95, 155) : RGB(28, 52, 82);
            HBRUSH cb = CreateSolidBrush(bg);
            HPEN nullPen = GetStockPen(NULL_PEN);
            HPEN oldPen = (HPEN)SelectObject(hdc, nullPen);
            HGDIOBJ oldBr = SelectObject(hdc, cb);
            Polygon(hdc, pts, 4);
            SelectObject(hdc, oldBr);
            SelectObject(hdc, oldPen);
            DeleteObject(cb);

            /* 选中态：底部 2px 亮蓝横条 */
            if (sel) {
                HPEN selPen = CreatePen(PS_SOLID, 2, COL_ACCENT);
                HPEN sp = (HPEN)SelectObject(hdc, selPen);
                MoveToEx(hdc, tl, tb - 1, NULL);
                LineTo(hdc, tr, tb - 1);
                SelectObject(hdc, sp);
                DeleteObject(selPen);
            }

            /* 文字 */
            SetTextColor(hdc, sel ? RGB(255, 255, 255) : RGB(170, 190, 215));
            SetBkMode(hdc, TRANSPARENT);
            RECT txr = {tl + 2, tt + 2, tr - 2, tb - 2};
            if (unread > 0) {
                WCHAR lab[32];
                if (unread > 99) unread = 99;
                _snwprintf(lab, 32, L"%ls · %d", label, unread);
                DrawTextW(hdc, lab, -1, &txr,
                          DT_CENTER | DT_VCENTER | DT_SINGLELINE | DT_NOPREFIX);

                /* 红点 */
                int cx = tr - 10, cy = tt + 10;
                HBRUSH rb = CreateSolidBrush(COL_BAD);
                RECT br = {cx - 5, cy - 5, cx + 5, cy + 5};
                FillRect(hdc, &br, rb);
                DeleteObject(rb);
            } else {
                DrawTextW(hdc, label, -1, &txr,
                          DT_CENTER | DT_VCENTER | DT_SINGLELINE | DT_NOPREFIX);
            }

            g_tabRects[g_tabCount++] = cr;
            xcur = cr.right + gap;
        }

        g_titleH = TITLE_H;
    }
    SelectObject(hdc, oldFont);

    /* 字体修复：消息区必须选 g_fontLog（之前没选，全用系统默认！） */
    HFONT msgOldFont = NULL;
    if (g_fontLog) msgOldFont = (HFONT)SelectObject(hdc, g_fontLog);

    /* 输入框底部区域 —— 被动模式下隐藏输入框区域 */
    int inputY = H - INPUT_H - PANEL_PAD;
    /* 私聊 Tab 还多一个下拉框，让输入框稍微窄一点 */
    if (g_curTab == TAB_WHISPER && g_hCombo) {
        RECT cr;
        GetWindowRect(g_hCombo, &cr);
        ScreenToClient(hwnd, (LPPOINT)&cr);
        /* 确保下拉框在输入框左侧 */
        /* 位置在 CreateProxyWindow 里设，这里只是边框位置 */
    }

    /* ===== 消息区 =====
     * 被动模式：只显示消息流，隐藏 Tab 标题区和输入框
     * 主动模式：正常布局
     * TAB_ALL（综合）：遍历 0..3 合并显示 */
    int msgAreaTop;
    if (1 /* simplified: always active */) {
        /* 主动模式：如果 Tab 梯形全隐藏（eachW=0），顶上去不留空 */
        msgAreaTop = (g_tabCount > 0) ? (g_titleH + 4) : 4;
    } else {
        msgAreaTop = 4;
    }
    int msgAreaBottom = (1 /* simplified: always active */ ? (inputY - 10) : (H - PANEL_PAD));
    RECT area = {PANEL_PAD, msgAreaTop, W - PANEL_PAD, msgAreaBottom};
    int availW = area.right - area.left - 11;

    TEXTMETRIC tm;
    GetTextMetrics(hdc, &tm);
    int lineH = tm.tmHeight + tm.tmExternalLeading;
    if (lineH <= 0) lineH = 16;

    /* ========== 综合流渲染：按 seq 时间轴严格排序 ========== */
    typedef struct { int tab; int idx; DWORD seq; } TabIdx;
    TabIdx allItems[MSG_PER_TAB * 4];
    int allCount = 0;
    int total = 0;

    EnterCriticalSection(&g_msgLock);

    if (g_curTab == TAB_ALL) {
        /* 综合流：收集 0..3 四个 tab 所有消息，带 seq */
        for (int t = 0; t < 4 && allCount < MSG_PER_TAB * 4; ++t) {
            TabBuf *b = &g_tabs[t];
            for (int i = 0; i < b->count && allCount < MSG_PER_TAB * 4; ++i) {
                Msg *m = &b->msgs[(b->head + i) % MSG_PER_TAB];
                allItems[allCount].tab = t;
                allItems[allCount].idx = i;
                allItems[allCount].seq = m->id;
                ++allCount;
            }
        }
        /* 按 seq 升序排序（时间轴从旧→新）*/
        for (int i = 1; i < allCount; ++i) {
            TabIdx tmp = allItems[i];
            int j = i - 1;
            while (j >= 0 && allItems[j].seq > tmp.seq) {
                allItems[j + 1] = allItems[j];
                --j;
            }
            allItems[j + 1] = tmp;
        }
        /* 画（算 total 时按 seq 顺序） */
        for (int k = 0; k < allCount; ++k) {
            MsgView v;
            int t = allItems[k].tab, i = allItems[k].idx;
            if (!MakeView(t, i, &v)) continue;
            total += DrawMsgBlock(hdc, &v, area.left, 0, availW, FALSE, lineH) + MSG_GAP;
        }
    } else {
        /* 普通 tab：直接画 g_tabs[g_curTab] */
        TabBuf *b = &g_tabs[g_curTab];
        for (int i = 0; i < b->count; ++i) {
            MsgView v;
            if (!MakeView(g_curTab, i, &v)) continue;
            total += DrawMsgBlock(hdc, &v, area.left, 0, availW, FALSE, lineH) + MSG_GAP;
        }
    }
    LeaveCriticalSection(&g_msgLock);
    if (total > 0) total -= MSG_GAP;

    g_contentH = total;
    g_chatAreaH = area.bottom - area.top;

    /* scroll 用 TAB_ALL 存 */
    {
        TabBuf *b = &g_tabs[g_curTab == TAB_ALL ? TAB_ALL : g_curTab];
        int maxS = total > g_chatAreaH ? total - g_chatAreaH : 0;
        if (b->scroll > maxS) b->scroll = maxS;
        if (b->scroll < 0) b->scroll = 0;
    }

    /* 绘制消息内容 */
    EnterCriticalSection(&g_msgLock);
    {
        int y = area.bottom - total + g_tabs[g_curTab == TAB_ALL ? TAB_ALL : g_curTab].scroll;
        int saved = SaveDC(hdc);
        IntersectClipRect(hdc, area.left, area.top, area.right, area.bottom);
        g_rowCount = 0;

        if (g_curTab == TAB_ALL) {
            /* 综合流绘制 —— MsgView.head 已含频道名（如"队伍 · melodyofcanon"） */
            for (int k = 0; k < allCount; ++k) {
                int t = allItems[k].tab, i = allItems[k].idx;
                MsgView v;
                if (!MakeView(t, i, &v)) continue;

                int bh = DrawMsgBlock(hdc, &v, area.left, y, availW, TRUE, lineH);
                if (y + bh > area.top && y < area.bottom && g_rowCount < MSG_PER_TAB) {
                    g_rows[g_rowCount].index = i;
                    g_rows[g_rowCount].rc = area;
                    g_rows[g_rowCount].rc.top = y;
                    g_rows[g_rowCount].rc.bottom = y + bh;
                    ++g_rowCount;
                }
                y += bh + MSG_GAP;
            }
        } else {
            /* 普通 tab 绘制 */
            TabBuf *b = &g_tabs[g_curTab];
            for (int i = 0; i < b->count; ++i) {
                MsgView v;
                int bh;
                if (!MakeView(g_curTab, i, &v)) continue;
                bh = DrawMsgBlock(hdc, &v, area.left, y, availW, TRUE, lineH);
                if (y + bh > area.top && y < area.bottom && g_rowCount < MSG_PER_TAB) {
                    g_rows[g_rowCount].index = i;
                    g_rows[g_rowCount].rc = area;
                    g_rows[g_rowCount].rc.top = y;
                    g_rows[g_rowCount].rc.bottom = y + bh;
                    ++g_rowCount;
                }
                y += bh + MSG_GAP;
            }
            /* 切到当前 Tab 就清未读 */
            if (b->count > 0 && b->unread > 0) {
                b->unread = 0;
            }
        }
        RestoreDC(hdc, saved);
    }
    LeaveCriticalSection(&g_msgLock);

    /* 空态提示 */
    EnterCriticalSection(&g_msgLock);
    if (g_rowCount == 0) {
        BOOL reallyEmpty = (g_curTab == TAB_ALL) ? (allCount == 0) : (g_tabs[g_curTab].count == 0);
        if (reallyEmpty) {
            SetTextColor(hdc, COL_DIM);
            RECT er = area;
            const WCHAR *empty =
                (g_curTab == TAB_SYSTEM) ? L"暂无系统通知" :
                (g_curTab == TAB_PARTY)  ? L"暂无组队消息" :
                (g_curTab == TAB_WHISPER)? L"暂无私聊" :
                (g_curTab == TAB_ALL)    ? L"暂无聊天消息" : L"暂无队伍消息";
            DrawTextW(hdc, empty, -1, &er,
                      DT_CENTER | DT_VCENTER | DT_SINGLELINE | DT_NOPREFIX);
        }
    }
    LeaveCriticalSection(&g_msgLock);

    /* ===== 以下只在主动模式绘制 ===== */
    if (1 /* simplified: always active */) {
        /* 输入框边框 */
        HPEN ip = CreatePen(PS_SOLID, 1, RGB(70, 110, 150));
        HGDIOBJ oip = SelectObject(hdc, ip);
        HGDIOBJ oib = SelectObject(hdc, GetStockObject(NULL_BRUSH));
        Rectangle(hdc, PANEL_PAD - 2, inputY - 2, W - PANEL_PAD + 2, inputY + INPUT_H + 2);
        SelectObject(hdc, oip);
        SelectObject(hdc, oib);
        DeleteObject(ip);

        /* 右上角状态 */
        if (g_status[0]) {
            int xright = (g_curTab == TAB_WHISPER && g_hCombo) ?
                (GetDlgCtrlID(g_hCombo) ? PANEL_PAD : W - PANEL_PAD) : W - PANEL_PAD;
            RECT sr = {xright - 140, 10, W - PANEL_PAD, 28};
            if (sr.left < sr.right) {
                BOOL bad = _wcsnicmp(g_status, L"发送失败", 4) == 0 ||
                           _wcsnicmp(g_status, L"翻译失败", 4) == 0 ||
                           _wcsnicmp(g_status, L"没有", 2) == 0;
                SetTextColor(hdc, bad ? COL_BAD : COL_ACCENT);
                DrawTextW(hdc, g_status, -1, &sr,
                          DT_RIGHT | DT_TOP | DT_SINGLELINE | DT_NOPREFIX | DT_END_ELLIPSIS);
            }
        }
    }

    /* 还原消息区字体 */
    if (msgOldFont) SelectObject(hdc, msgOldFont);
}

/* ------------------------------------------------------------------ */
/* 显示 / 隐藏 / Tab 切换                                               */
/* ------------------------------------------------------------------ */
static void ComputeAutoPos(int *x, int *y)
{
    RECT rc;
    if (!SystemParametersInfoW(SPI_GETWORKAREA, 0, &rc, 0)) {
        rc.left = 0; rc.top = 0;
        rc.right = GetSystemMetrics(SM_CXSCREEN);
        rc.bottom = GetSystemMetrics(SM_CYSCREEN);
    }
    int sw = rc.right - rc.left;
    *x = rc.left + (sw - g_width) / 2;   /* 水平居中工作区 */
    *y = rc.bottom - g_height - 40;     /* 底部偏上一点 */
    if (*x < rc.left) *x = rc.left;
    if (*x + g_width > rc.right) *x = rc.right - g_width;
    if (*y < rc.top)  *y = rc.top;
}

static void SwitchTab(int tab, BOOL focusEdit)
{
    if (tab < 0 || tab >= TAB_COUNT) return;
    if (g_curTab == tab) {
        if (focusEdit) SetFocus(g_hEdit);
        return;
    }

    /* 保存旧 Tab 草稿，加载新 Tab 草稿 */
    {
        int n;
        WCHAR cur[MAX_DRAFT];
        n = GetWindowTextW(g_hEdit, cur, MAX_DRAFT - 1);
        cur[n > 0 ? n : 0] = 0;
        wcsncpy(g_drafts[g_curTab], cur, MAX_DRAFT - 1);
        g_drafts[g_curTab][MAX_DRAFT - 1] = 0;

        g_curTab = tab;
        /* Tab 切换重置翻译状态 */
        ++g_gen;
        g_showingTr = FALSE;
        g_sendPending = FALSE;
        g_selfChange = TRUE;
        SetWindowTextW(g_hEdit, g_drafts[tab]);
        g_selfChange = FALSE;
        n = GetWindowTextLengthW(g_hEdit);
        SendMessageW(g_hEdit, EM_SETSEL, n, n);
    }

    /* 翻译门槛也会变：切到私聊就不自动翻中；切到其他 Tab 保持 auto→en */
    if (g_curTab == TAB_WHISPER && g_replyTo[0] && g_hCombo) {
        int idx = SendMessageW(g_hCombo, CB_FINDSTRINGEXACT, -1, (LPARAM)g_replyTo);
        if (idx != CB_ERR) SendMessageW(g_hCombo, CB_SETCURSEL, idx, 0);
    }
    /* 切 Tab 后把未读数清零 */
    EnterCriticalSection(&g_msgLock);
    g_tabs[tab].unread = 0;
    LeaveCriticalSection(&g_msgLock);

    /* 私聊 Tab：把 ComboBox 显示出来，其他 Tab 隐藏；并重新定位 + 置顶。
     * lua 模式下没有传统面板，EDIT 位置由 Lua 每帧的 EDIT| 坐标控制，
     * 这里绝不能按 g_hPanel(隐藏空面板) 的客户区去 SetWindowPos，
     * 否则 EDIT 会被挪到屏幕左上角。 */
    if (g_hCombo && !g_luaUi) {
        if (tab == TAB_WHISPER) {
            RECT rc;
            GetClientRect(g_hPanel, &rc);
            int inputY = rc.bottom - INPUT_H - PANEL_PAD;
            SetWindowPos(g_hCombo, HWND_TOP,
                         PANEL_PAD, inputY + 4,
                         134, INPUT_H - 8,
                         SWP_NOACTIVATE);
            UpdateWhisperCombo();
            ShowWindow(g_hCombo, SW_SHOW);
            BringWindowToTop(g_hCombo);
            /* 同步 Edit 位置 */
            SetWindowPos(g_hEdit, NULL,
                         PANEL_PAD + 146, inputY + 4,
                         rc.right - 2 * PANEL_PAD - 146 - 12, INPUT_H - 8,
                         SWP_NOACTIVATE);
        } else {
            ShowWindow(g_hCombo, SW_HIDE);
            /* Edit 回到全宽 */
            RECT rc;
            GetClientRect(g_hPanel, &rc);
            int inputY = rc.bottom - INPUT_H - PANEL_PAD;
            SetWindowPos(g_hEdit, HWND_TOP,
                         PANEL_PAD, inputY + 4,
                         rc.right - 2 * PANEL_PAD, INPUT_H - 8,
                         SWP_NOACTIVATE);
        }
    }

    InvalidatePanel();
    if (focusEdit && g_hEdit) SetFocus(g_hEdit);
}

static void HideOverlay(BOOL refocus)
{
    HWND game;

    if (!g_hPanel) return;

    /* 关闭时保存当前 Tab 草稿 */
    {
        int n;
        WCHAR cur[MAX_DRAFT];
        n = GetWindowTextW(g_hEdit, cur, MAX_DRAFT - 1);
        cur[n > 0 ? n : 0] = 0;
        wcsncpy(g_drafts[g_curTab], cur, MAX_DRAFT - 1);
        g_drafts[g_curTab][MAX_DRAFT - 1] = 0;
    }

    g_committing = TRUE;
    g_active = FALSE;
    /* 取消置顶 —— 回到正常窗口 Z-order，不挡其他软件 */
    SetWindowPos(g_hPanel, HWND_NOTOPMOST, 0, 0, 0, 0,
                 SWP_NOMOVE | SWP_NOSIZE | SWP_NOACTIVATE | SWP_HIDEWINDOW);
    ShowWindow(g_hPanel, SW_HIDE);

    if (g_hCombo) ShowWindow(g_hCombo, SW_HIDE);

    game = g_gameHwnd;
    DetachFromGame();
    g_gameHwnd = NULL;
    g_gameTid = 0;

    if (refocus && game) {
        HWND root = GetAncestor(game, GA_ROOT);
        if (!root) root = game;
        SetForegroundWindow(root);
        SetFocus(root);
    }

    g_showingTr = FALSE;
    g_sendPending = FALSE;
    ++g_gen;
    g_status[0] = 0;
    g_committing = FALSE;
    InvalidatePanel();
}

/* ---- 简化版：不再需要 StartPassiveTimer/StopPassiveTimer/ResetPassiveTimer ----
 * Ctrl+Enter toggle 开关，没有任何自动 fade/超时/前台检测 */

/* ---- Ctrl+Enter toggle 开关（简化版） ----
 * 开：Show + HWND_TOPMOST + CaptureGameFocus + SetFocus 输入框
 * 关：Hide
 * 唯一热键：Ctrl+Enter（删掉 F3、被动模式、fade、空闲超时、前台检测） */
static void SetChatWindowMode(BOOL show)
{
    if (!g_hPanel) return;
    if (show) {
        DWORD ex = GetWindowLongW(g_hPanel, GWL_EXSTYLE);
        ex &= ~WS_EX_TRANSPARENT;   /* 去掉点击穿透 */
        SetWindowLongW(g_hPanel, GWL_EXSTYLE, ex);
        SetLayeredWindowAttributes(g_hPanel, 0, 200, LWA_ALPHA);  /* 提高不透明度：文字随之变亮 */
        ShowWindow(g_hPanel, SW_SHOW);
        SetWindowPos(g_hPanel, HWND_TOPMOST, 0, 0, 0, 0,
                     SWP_NOMOVE | SWP_NOSIZE | SWP_NOACTIVATE);
        if (g_hEdit) ShowWindow(g_hEdit, SW_SHOW);
        if (g_hCombo && IsWindowVisible(g_hCombo)) ShowWindow(g_hCombo, SW_SHOW);
        UpdateWindow(g_hPanel);   /* 立刻触发 PaintPanel —— g_tabRects 填好！ */
        CaptureGameFocus();   /* 抓游戏聊天框 HWND（上屏用） */
        /* 不 SetForegroundWindow！不抢游戏前台焦点！ */
    } else {
        ShowWindow(g_hPanel, SW_HIDE);
    }
    InvalidatePanel();
}

static void ActivateProxy(void)
{
    (void)ComputeAutoPos;  /* 保留以备将来用 */
    if (g_active || !g_hPanel || !g_hEdit) return;

    CaptureGameFocus();
    g_active = TRUE;
    g_showingTr = FALSE;
    g_sendPending = FALSE;
    g_status[0] = 0;

    /* 打开时重新定位输入框/ComboBox */
    {
        RECT rc;
        GetClientRect(g_hPanel, &rc);
        int W = rc.right, H = rc.bottom;
        int inputY = H - INPUT_H - PANEL_PAD;

        /* 先把输入框移到正确位置；私聊 Tab 时左边留位置给 ComboBox */
        int comboW = 0;
        if (g_hCombo && g_curTab == TAB_WHISPER) {
            comboW = 140;
            SetWindowPos(g_hCombo, HWND_TOP,
                         PANEL_PAD, inputY + 4,
                         comboW - 6, INPUT_H - 8,
                         SWP_NOACTIVATE);
            /* 打开时刷新一次（完整重建，防首次空白） */
            UpdateWhisperCombo();
            ShowWindow(g_hCombo, SW_SHOW);
            BringWindowToTop(g_hCombo);
        } else if (g_hCombo) {
            ShowWindow(g_hCombo, SW_HIDE);
        }

        SetWindowPos(g_hEdit, (g_hCombo && IsWindowVisible(g_hCombo)) ? NULL : HWND_TOP,
                     PANEL_PAD + comboW + 6, inputY + 4,
                     W - 2 * PANEL_PAD - comboW - 12, INPUT_H - 8,
                     SWP_NOACTIVATE);
    }

    /* 加载当前 Tab 草稿 */
    {
        int n;
        g_selfChange = TRUE;
        SetWindowTextW(g_hEdit, g_drafts[g_curTab]);
        g_selfChange = FALSE;
        n = GetWindowTextLengthW(g_hEdit);
        SendMessageW(g_hEdit, EM_SETSEL, n, n);
    }
    ++g_gen;

    ShowWindow(g_hPanel, SW_SHOW);
    AttachToGame();
    /* 不 SetForegroundWindow！不抢游戏前台焦点！
     * 窗口有 WS_EX_NOACTIVATE，不会抢焦点。用户直接点输入框会有焦点。 */
    SetFocus(g_hEdit);

    ScheduleChatTranslations();
    InvalidatePanel();
}

/* ------------------------------------------------------------------ */
/* 上屏核心：PipeToGame —— 逐字符 SendMessageTimeoutW WM_CHAR          */
/* ------------------------------------------------------------------ */

/* 把文本灌回游戏焦点框（逐字符 SendMessageTimeoutW —— 原始版本的可靠实现） */
static void PipeToGame(const WCHAR *text)
{
    if (!g_gameHwnd || !text) {
        ChatLog(L"pipe: skip gameHwnd=%p text=%p", g_gameHwnd, text);
        return;
    }
    ChatLog(L"pipe: target=%p len=%d text=\"%ls\"", g_gameHwnd, (int)wcslen(text), text);
    int sent = 0, fail = 0;
    for (const WCHAR *p = text; *p; ++p) {
        DWORD_PTR res = 0;
        LRESULT ok = SendMessageTimeoutW(g_gameHwnd, WM_CHAR, (WPARAM)*p, 0,
                            SMTO_ABORTIFHUNG | SMTO_NOTIMEOUTIFNOTHUNG,
                            300, &res);
        if (ok == 0) {
            ++fail;
            ChatLog(L"pipe: WM_CHAR '%lc' FAILED timeout/abort", *p);
        } else {
            ++sent;
        }
        Sleep(1);
    }
    ChatLog(L"pipe: done sent=%d fail=%d total=%d", sent, fail, sent + fail);
}

/* 分段灌入：GFx 命令（/r /w /t）需要分阶段灌让它有时间解析
 * 规则：如果文本以 "/r " "/w " "/t " 开头，就拆成：
 *   段1: 命令前缀 "/r "  → Sleep 300ms 让 GFx 切到"等玩家名"状态
 *   段2: 玩家名 + 空格  → Sleep 200ms 让 GFx 锁定回复对象
 *   段3: 正文（原样灌）
 * 普通聊天（不以这些前缀开头）直接一次灌完 */
static void SplitPipe(const WCHAR *text)
{
    if (!text || !text[0]) return;

    /* 检测 /r  /w  /t 前缀（必须跟空格） */
    const WCHAR *prefixes[] = { L"/r ", L"/w ", L"/t ", L"/reply ", L"/whisper ", L"/team ", NULL };
    const WCHAR *prefix = NULL;
    for (int i = 0; prefixes[i]; ++i) {
        int plen = (int)wcslen(prefixes[i]);
        if (_wcsnicmp(text, prefixes[i], plen) == 0) {
            prefix = prefixes[i];
            break;
        }
    }

    if (!prefix) {
        /* 普通聊天 —— 一次灌完 */
        ChatLog(L"split: plain text (no command prefix)");
        PipeToGame(text);
        return;
    }

    /* 找玩家名：prefix 之后到下一个空格之间的内容 */
    int plen = (int)wcslen(prefix);
    const WCHAR *afterPrefix = text + plen;
    const WCHAR *sp = wcschr(afterPrefix, L' ');

    if (!sp || sp == afterPrefix) {
        /* prefix 后面没玩家名，直接一次灌（可能不完整，但比卡住好） */
        ChatLog(L"split: command '%ls' but no player name — pipe as-is", prefix);
        PipeToGame(text);
        return;
    }

    /* 分三段 */
    int nameLen = (int)(sp - afterPrefix);
    WCHAR segPlayer[256] = {0};
    if (nameLen >= 255) nameLen = 255;
    wcsncpy(segPlayer, afterPrefix, nameLen);
    segPlayer[nameLen] = 0;

    const WCHAR *segBody = sp + 1;  /* 玩家名后的正文（跳过那个空格） */

    WCHAR segPrefix[16] = {0};
    wcscpy(segPrefix, prefix);

    ChatLog(L"split: cmd='%ls' player='%ls' body=\"%ls\"", segPrefix, segPlayer, segBody);

    /* 段1：命令前缀（带尾空格） */
    ChatLog(L"split: step1 pipe prefix");
    PipeToGame(segPrefix);
    Sleep(350);   /* GFx 需要时间切到"等待玩家名输入"状态 */

    /* 段2：玩家名 + 空格（让 GFx 锁定回复对象） */
    WCHAR seg2[300];
    _snwprintf(seg2, 300, L"%ls ", segPlayer);
    ChatLog(L"split: step2 pipe player+space");
    PipeToGame(seg2);
    Sleep(250);   /* GFx 锁定回复对象，准备接收正文 */

    /* 段3：正文 */
    if (segBody && segBody[0]) {
        ChatLog(L"split: step3 pipe body");
        PipeToGame(segBody);
    }
    ChatLog(L"split: ALL DONE");
}

/* 完全照搬原始版本 CommitAndReturn —— 因为用户先 Enter 开游戏聊天框
 * 再 Ctrl+Enter 弹 mod，此时 ActivateProxy 里 CaptureGameFocus 抓到的
 * hwndFocus 已经是游戏聊天框的 HWND，直接 SetForeground + SetFocus 还给它
 * 然后逐字符 PipeToGame，不要自己再发 Enter！ */
static void PasteToGameNativeChat(const WCHAR *text)
{
    if (!text || !text[0]) return;
    ChatLog(L"paste: start len=%d text=\"%ls\"", (int)wcslen(text), text);

    HWND keepGame = g_gameHwnd;
    ChatLog(L"paste: keepGame=%p (should be game chatbox HWND)", keepGame);
    if (!keepGame) { ChatLog(L"paste: no gameHwnd captured"); return; }

    ShowWindow(g_hPanel, SW_HIDE);
    g_active = FALSE;
    ChatLog(L"paste: overlay hidden");

    /* 先把焦点还给游戏聊天框 HWND（ActivateProxy 里预先抓到的） */
    SetForegroundWindow(keepGame);
    SetFocus(keepGame);
    Sleep(50);

    /* 分段灌入（/r /w /t 等命令前缀会自动拆三段让 GFx 有时间解析） */
    SplitPipe(text);

    DetachFromGame();
    g_gameHwnd = NULL;
    g_gameTid  = 0;

    ChatLog(L"paste: DONE — user presses Enter in game chatbox to send");
}

/* lua overlay 模式：原生 EDIT 覆盖对齐到 ImGui 输入框占位处。
 * show=TRUE  → 移到 Lua 提供的屏幕坐标、置顶、显示、抓焦点、AttachToGame（上屏用）
 * show=FALSE → 隐藏 EDIT，Detach，归还焦点给游戏 */
static void LuaEditShow(BOOL show)
{
    if (!g_luaUi || !g_hEdit) return;

    if (show) {
        /* 坐标必须有效（宽高够、x/y 非 0），否则首帧 0,0 会把 EDIT 丢到屏幕左上角 */
        if (!g_luaEditSeen || g_luaEditW < 80 || g_luaEditH < 12 ||
            g_luaEditX <= 0 || g_luaEditY <= 0) return;

        /* lua 模式下每帧都会收到 EDIT| 坐标，无条件 SetWindowPos 最稳：
         * 任何外部因素(切标签/拖动/传统定位代码残留)把 EDIT 挪走后，
         * 下一帧坐标一到就立刻拉回，杜绝"跳到左上角"卡住。 */
        {
            int ex = g_luaEditX + g_luaEditXOffset;
            int ey = g_luaEditY + g_luaEditYOffset;
            int eh = g_luaEditH;
            SetWindowPos(g_hEdit, HWND_TOPMOST,
                         ex, ey, g_luaEditW, eh,
                         SWP_NOACTIVATE);
            g_luaEditLastX = g_luaEditX; g_luaEditLastY = ey;
            g_luaEditLastW = g_luaEditW; g_luaEditLastH = eh;
        }

        if (!IsWindowVisible(g_hEdit)) ShowWindow(g_hEdit, SW_SHOW);
        if (!g_active) {
            CaptureGameFocus();      /* 抓游戏聊天框 HWND，供上屏用 */
            g_active = TRUE;
            g_committing = TRUE;
            {
                int n;
                g_selfChange = TRUE;
                SetWindowTextW(g_hEdit, g_drafts[g_curTab]);
                g_selfChange = FALSE;
                n = GetWindowTextLengthW(g_hEdit);
                SendMessageW(g_hEdit, EM_SETSEL, n, n);
            }
            g_committing = FALSE;
            ++g_gen;
            ScheduleChatTranslations();
            AttachToGame();
            /* 不 SetForegroundWindow / SetActiveWindow：EDIT 有 WS_EX_NOACTIVATE，
             * 只 AttachThreadInput + SetFocus 就能收到键盘（Enter/Tab/文字）。
             * 抢前台会让游戏失焦 → ImGui 标签点不了、窗口拖不动、鼠标重影。 */
            SetFocus(g_hEdit);
            /* 只在刚激活的这一帧 SetFocus。坐标跟随每帧调用时不要重复抢焦点。 */
        }
    } else {
        if (g_active) {
            /* 保存当前 Tab 草稿 */
            int n;
            /* 清掉落位缓存，下次激活强制重新 SetWindowPos */
            g_luaEditLastX = g_luaEditLastY = g_luaEditLastW = g_luaEditLastH = -1;
            WCHAR cur[MAX_DRAFT];
            n = GetWindowTextW(g_hEdit, cur, MAX_DRAFT - 1);
            cur[n > 0 ? n : 0] = 0;
            wcsncpy(g_drafts[g_curTab], cur, MAX_DRAFT - 1);
            g_drafts[g_curTab][MAX_DRAFT - 1] = 0;

            g_committing = TRUE;
            g_active = FALSE;
            ShowWindow(g_hEdit, SW_HIDE);
            DetachFromGame();
            g_gameHwnd = NULL;
            g_gameTid = 0;
            g_showingTr = FALSE;
            g_sendPending = FALSE;
            ++g_gen;
            g_status[0] = 0;
            g_committing = FALSE;
        } else if (IsWindowVisible(g_hEdit)) {
            ShowWindow(g_hEdit, SW_HIDE);
        }
    }
}

static void PerformSend(int ch, const WCHAR *rec, const WCHAR *body)
{
    WCHAR fullText[MAX_DRAFT];
    fullText[0] = 0;

    if (ch == ChatChannelWhisper() && rec && rec[0]) {
        /* body 可能是：
         *   a) 纯正文 "hello" （用户没写 /r，从 ComboBox 选的）→ 要拼 /r rec body
         *   b) "/r 玩家名 正文" （SplitPipe 能识别，直接发）
         *   c) "玩家名 正文"（SendCurrent 拆了 /r 但 body 残留了 rec）→ 去掉残留再拼
         */
        if (_wcsnicmp(body, L"/r ", 3) == 0 || _wcsnicmp(body, L"/w ", 3) == 0) {
            /* 已经带命令前缀 → SplitPipe 自己处理，原样发 */
            wcscpy(fullText, body);
            ChatLog(L"send: whisper body has cmd prefix → \"%ls\"", fullText);
        } else {
            /* body 可能残留了 "rec " 前缀（SendCurrent 拆 /r 时留下的），去掉 */
            const WCHAR *cleanBody = body;
            int reclen = (int)wcslen(rec);
            if (_wcsnicmp(body, rec, reclen) == 0 && body[reclen] == L' ')
                cleanBody = body + reclen + 1;

            _snwprintf(fullText, MAX_DRAFT, L"/r %ls %ls", rec, cleanBody);
            ChatLog(L"send: whisper rec='%ls' cleanBody=\"%ls\" → full=\"%ls\"", rec, cleanBody, fullText);
        }
        PasteToGameNativeChat(fullText);
    } else {
        ChatLog(L"send: channel=%d body=\"%ls\"", ch, body);
        PasteToGameNativeChat(body);
    }

    /* UI 收尾（overlay 已经被 PasteToGameNativeChat 关了） */
    g_showingTr = FALSE;
    SetWindowTextW(g_hEdit, L"");
    ++g_gen;
    /* lua 模式：发送后回静默态，隐藏顶层 EDIT */
    if (g_luaUi && g_hEdit) ShowWindow(g_hEdit, SW_HIDE);
}

/* 前置声明 —— SendCurrent 里要用（定义在后面） */
static int DetectCommandPrefix(const WCHAR *text, WCHAR *prefix, int prefixCap);
static void SetEditText(const WCHAR *txt);

static void SendCurrent(void)
{
    WCHAR text[MAX_DRAFT];
    WCHAR rec[MAX_REPLY];
    const WCHAR *body;
    int n, ch = ChatChannelTeam();

    n = GetWindowTextW(g_hEdit, text, MAX_DRAFT - 1);
    text[n > 0 ? n : 0] = 0;
    if (!text[0]) return;

    rec[0] = 0;
    body = text;

    if (_wcsnicmp(text, L"/w ", 3) == 0) {
        const WCHAR *p = text + 3;
        const WCHAR *sp = wcschr(p, L' ');
        if (!sp || sp == p) { SetStatus(L"格式：/w 玩家名 消息"); return; }
        {
            int ln = (int)(sp - p);
            if (ln > MAX_REPLY - 1) ln = MAX_REPLY - 1;
            wcsncpy(rec, p, ln); rec[ln] = 0;
        }
        body = sp + 1;
        while (*body == L' ') ++body;
        ch = ChatChannelWhisper();
    } else if (_wcsnicmp(text, L"/r ", 3) == 0) {
        if (!g_replyTo[0]) { SetStatus(L"还没有可回复的私聊"); return; }
        wcscpy(rec, g_replyTo);
        body = text + 3;
        while (*body == L' ') ++body;
        ch = ChatChannelWhisper();
    } else if (_wcsnicmp(text, L"/p ", 3) == 0) {
        ch = ChatChannelParty();
        body = text + 3;
        while (*body == L' ') ++body;
    } else if (_wcsnicmp(text, L"/t ", 3) == 0) {
        ch = ChatChannelTeam();
        body = text + 3;
        while (*body == L' ') ++body;
    } else if (_wcsnicmp(text, L"/s ", 3) == 0) {
        /* 显式指定私聊对象：/s 名字 消息 */
        const WCHAR *p = text + 3;
        const WCHAR *sp = wcschr(p, L' ');
        if (sp && sp != p) {
            int ln = (int)(sp - p);
            if (ln > MAX_REPLY - 1) ln = MAX_REPLY - 1;
            wcsncpy(rec, p, ln); rec[ln] = 0;
            body = sp + 1;
            while (*body == L' ') ++body;
            ch = ChatChannelWhisper();
        }
    } else {
        /* 按当前 Tab 的默认频道 */
        switch (g_curTab) {
        case TAB_PARTY:   ch = ChatChannelParty(); break;
        case TAB_WHISPER:
            /* 私聊 Tab：若有下拉选中则用，否则去 g_replyTo */
            if (g_hCombo) {
                int idx = (int)SendMessageW(g_hCombo, CB_GETCURSEL, 0, 0);
                if (idx != CB_ERR) {
                    WCHAR buf[MAX_REPLY];
                    buf[0] = 0;
                    SendMessageW(g_hCombo, CB_GETLBTEXT, idx, (LPARAM)buf);
                    if (buf[0]) wcsncpy(rec, buf, MAX_REPLY - 1);
                }
            }
            if (!rec[0] && g_replyTo[0]) wcsncpy(rec, g_replyTo, MAX_REPLY - 1);
            if (!rec[0]) { SetStatus(L"请在下拉框选私聊对象，或用 /w 玩家名 消息"); return; }
            ch = ChatChannelWhisper();
            break;
        case TAB_TEAM:
        case TAB_SYSTEM:
        default:          ch = ChatChannelTeam(); break;
        }
    }

    if (!body[0]) return;
    if (ch == ChatChannelWhisper() && !rec[0]) { SetStatus(L"没有私聊对象"); return; }

    /* 需要翻译吗？*/
    if (g_autoTrSend && g_trEnabled && !g_showingTr && NeedsInputTranslation(body)) {
        /* 命令前缀：只翻 body，前缀保留原样（OnTabKey 同样逻辑） */
        DetectCommandPrefix(text, g_trPrefix, 127);  /* text 是完整输入框内容，DetectCommandPrefix 能找到前缀 */
        g_sendPending = TRUE;
        g_pendCh = ch;
        wcsncpy(g_pendRec, rec, MAX_REPLY - 1);
        g_pendRec[MAX_REPLY - 1] = 0;
        if (StartTranslation(body)) {
            SetStatus(L"翻译中…");
        } else if (g_trBusy) {
            SetStatus(L"翻译中…");
        } else {
            g_sendPending = FALSE;
            SetStatus(L"翻译失败，未发送");
        }
        return;
    }

    PerformSend(ch, rec, body);
}

/* ------------------------------------------------------------------ */
/* 输入框：IME 组合判定 / Tab 翻译 / 快捷键                              */
/* ------------------------------------------------------------------ */
static BOOL IsComposing(void)
{
    BOOL composing = FALSE;
    HIMC himc = ImmGetContext(g_hEdit);
    if (himc) {
        DWORD len = ImmGetCompositionStringW(himc, GCS_COMPSTR, NULL, 0);
        composing = ((int)len > 0);
        ImmReleaseContext(g_hEdit, himc);
    }
    return composing;
}

static void SetEditText(const WCHAR *txt)
{
    int len;
    g_selfChange = TRUE;
    SetWindowTextW(g_hEdit, txt);
    g_selfChange = FALSE;
    len = GetWindowTextLengthW(g_hEdit);
    SendMessageW(g_hEdit, EM_SETSEL, len, len);
}

/* 解析可能的命令前缀，返回前缀长度（0=没有命令）。
 * 支持：/r 名字  /w 名字  /s 名字  /t  /p  /c  /dnd  /reply  /whisper
 * 前缀后面必须有空格或就是字符串结尾 */
static int DetectCommandPrefix(const WCHAR *text, WCHAR *prefix, int prefixCap)
{
    if (!text || !text[0] || text[0] != L'/') return 0;

    /* /r 名字 /w 名字 /s 名字 → 命令+名字 */
    if (_wcsnicmp(text, L"/r ", 3) == 0 ||
        _wcsnicmp(text, L"/w ", 3) == 0 ||
        _wcsnicmp(text, L"/s ", 3) == 0) {
        const WCHAR *after = text + 3;
        const WCHAR *sp = wcschr(after, L' ');
        int nameLen = sp ? (int)(sp - after) : (int)wcslen(after);
        if (nameLen <= 0) return 0;
        int total = 3 + nameLen + (sp ? 1 : 0);  /* "/r " + 名字 + 末尾空格 */
        if (total > prefixCap) total = prefixCap;
        wcsncpy(prefix, text, total);
        prefix[total] = 0;
        return total;
    }
    if (_wcsnicmp(text, L"/reply ", 7) == 0 ||
        _wcsnicmp(text, L"/whisper ", 9) == 0) {
        int cmdLen = (_wcsnicmp(text, L"/reply ", 7) == 0) ? 7 : 9;
        const WCHAR *after = text + cmdLen;
        const WCHAR *sp = wcschr(after, L' ');
        int nameLen = sp ? (int)(sp - after) : (int)wcslen(after);
        if (nameLen <= 0) return 0;
        int total = cmdLen + nameLen + (sp ? 1 : 0);
        if (total > prefixCap) total = prefixCap;
        wcsncpy(prefix, text, total);
        prefix[total] = 0;
        return total;
    }

    /* 单字命令：/t /p /c /dnd 等，命令本身是前缀（后面必须跟空格或结尾） */
    const WCHAR *cmds[] = { L"/t ", L"/p ", L"/c ", L"/team ", L"/party ",
                            L"/dnd ", L"/settings ", L"/matchmaking ", NULL };
    for (int i = 0; cmds[i]; ++i) {
        int clen = (int)wcslen(cmds[i]);
        if (_wcsnicmp(text, cmds[i], clen) == 0) {
            if (clen > prefixCap) clen = prefixCap;
            wcsncpy(prefix, cmds[i], clen);
            prefix[clen] = 0;
            return clen;
        }
    }
    return 0;
}

static void OnTabKey(void)
{
    if (!g_trEnabled) return;

    if (g_showingTr) {
        /* Tab 还原原文 —— 如果之前存了前缀，前缀也要还原（存的时候 src 已经带前缀了）。
         * 关键：只有当前 EDIT 内容仍等于上次显示的译文时，才当作"还原"；
         * 若用户已删改过文字（lua 顶层 EDIT 收不到 EN_CHANGE，g_showingTr 没被清），
         * 则不能回显旧原文，应落到下面的正常翻译流程处理当前新内容。 */
        WCHAR src[4096], cur[4096];
        int n = GetWindowTextW(g_hEdit, cur, 4095);
        cur[n > 0 ? n : 0] = 0;
        EnterCriticalSection(&g_trLock);
        wcsncpy(src, g_srcText, 4095); src[4095] = 0;
        LeaveCriticalSection(&g_trLock);
        if (wcscmp(cur, g_shownTrText) == 0) {
            /* 内容未变 → 真正还原原文 */
            SetEditText(src);
            g_showingTr = FALSE;
            g_shownTrText[0] = 0;
            InvalidatePanel();
            return;
        }
        /* 内容已被用户改动 → 清状态，继续用当前内容重新翻译 */
        g_showingTr = FALSE;
        g_shownTrText[0] = 0;
    }

    WCHAR cur[4096];
    int n = GetWindowTextW(g_hEdit, cur, 4095);
    cur[n > 0 ? n : 0] = 0;
    if (n <= 0) return;

    /* 检测命令前缀 —— 只翻译 body，前缀保留原样 */
    WCHAR body[4096];
    int prefixLen = DetectCommandPrefix(cur, g_trPrefix, 127);
    if (prefixLen > 0) {
        wcsncpy(body, cur + prefixLen, 4095); body[4095] = 0;
        if (!body[0]) return;  /* 前缀后没内容，不翻 */
    } else {
        g_trPrefix[0] = 0;
        wcscpy(body, cur);
    }

    {
        /* 缓存命中检查：需要带前缀比对（srcText 里存的是完整字符串） */
        WCHAR cached[4096];
        BOOL hit = FALSE;
        WCHAR full[4096];
        if (g_trPrefix[0]) {
            _snwprintf(full, 4096, L"%ls%ls", g_trPrefix, body);
        } else {
            wcscpy(full, body);
        }
        EnterCriticalSection(&g_trLock);
        if (g_doneGen == g_gen && g_dstText[0] && wcscmp(full, g_srcText) == 0) {
            /* 缓存命中 —— 拼前缀回去 */
            if (g_trPrefix[0]) {
                _snwprintf(cached, 4096, L"%ls%ls", g_trPrefix, g_dstText);
            } else {
                wcsncpy(cached, g_dstText, 4095); cached[4095] = 0;
            }
            hit = TRUE;
        }
        LeaveCriticalSection(&g_trLock);

        if (hit) {
            SetEditText(cached);
            wcsncpy(g_shownTrText, cached, 4095); g_shownTrText[4095] = 0;
            g_showingTr = TRUE;
            InvalidatePanel();
            return;
        }
    }

    StartTranslation(body);
}

/* ------------------------------------------------------------------ */
/* 窗口过程                                                            */
/* ------------------------------------------------------------------ */
static LRESULT CALLBACK EditProc(HWND hwnd, UINT msg, WPARAM wp, LPARAM lp)
{
    switch (msg) {
    case WM_ERASEBKGND:
        if (g_luaUi) {
            /* 顶层 EDIT：自己画深色底，和 ImGui 面板配色一致 */
            HDC dc = (HDC)wp;
            RECT rc;
            GetClientRect(hwnd, &rc);
            HBRUSH br = CreateSolidBrush(COL_EDIT_BG);
            FillRect(dc, &rc, br);
            DeleteObject(br);
            return 1;
        }
        /* 传统模式：让 EDIT 控件不要自己擦白底；父窗口 PaintPanel 已经画好深色背景 */
        return 1;

    case WM_PAINT:
        /* 强制确保字体是我们的 g_fontLog（子类化后 EDIT 可能覆盖） */
        if (g_fontLog) SendMessageW(hwnd, WM_SETFONT, (WPARAM)g_fontLog, TRUE);
        break;

    case WM_KEYDOWN:
        if (wp == VK_RETURN) {
            BOOL plainEnter = !(GetKeyState(VK_CONTROL) & 0x8000)
                           && !(GetKeyState(VK_MENU)    & 0x8000);
            if (plainEnter && !IsComposing()) {
                SendCurrent();
                return 0;
            }
        } else if (wp == VK_TAB) {
            if (!IsComposing()) OnTabKey();
            return 0;
        } else if (wp == VK_ESCAPE) {
            HideOverlay(TRUE);
            return 0;
        } else if (wp == VK_F1) { SwitchTab(TAB_TEAM,  TRUE); return 0; }
        else if (wp == VK_F2) { SwitchTab(TAB_PARTY,   TRUE); return 0; }
        else if (wp == VK_F3) { SwitchTab(TAB_WHISPER, TRUE); return 0; }
        else if (wp == VK_F4) { SwitchTab(TAB_SYSTEM,  TRUE); return 0; }
        break;

    case WM_KILLFOCUS: {
        HWND nf = (HWND)lp;
        if (g_luaUi) {
            /* lua 模式：EDIT 失焦不隐藏窗口（标签由 Lua 画，焦点转移是正常的）
             * 只清一下状态；真正的静默由 Ctrl+Enter 桥接命令控制 */
            break;
        }
        if (g_active && !g_committing && nf) {
            /* 如果焦点是我们自己的（panel 或 combo 或它们的后代），不关 overlay */
            BOOL ours = FALSE;
            if (nf == g_hPanel || nf == g_hCombo) ours = TRUE;
            else if (g_hCombo && IsChild(g_hCombo, nf)) ours = TRUE;
            else if (g_hPanel && IsChild(g_hPanel, nf)) ours = TRUE;
            else {
                /* CBS_DROPDOWNLIST 的下拉 LISTBOX 是临时顶层窗口，
                 * 用 GetAncestor(GA_ROOT) 也能兜底判断 */
                HWND root = GetAncestor(nf, GA_ROOT);
                if (root == g_hPanel || root == g_hCombo) ours = TRUE;
            }
            if (!ours) HideOverlay(FALSE);
        }
        break;
    }

    default:
        break;
    }
    return CallWindowProcW(g_EditOldProc, hwnd, msg, wp, lp);
}

static LRESULT CALLBACK PanelProc(HWND hwnd, UINT msg, WPARAM wp, LPARAM lp)
{
    static DWORD lastHitLog = 0;
    /* 每 500ms 打一次消息流日志（用于 debug Tab 点击问题） */
    if (msg == WM_MOUSEMOVE || msg == WM_NCHITTEST || msg == WM_LBUTTONDOWN) {
        DWORD now = GetTickCount();
        if (now - lastHitLog > 200) {
            lastHitLog = now;
            ChatLog(L"[msg] WM_%d wp=%u lp=%ld", msg, (UINT)wp, (long)lp);
        }
    }
    switch (msg) {
    case WM_TIMER:
        /* 所有 TIMER 已删：被动 fade、前台检测、空闲超时 — 全部清除。
         * 简化成 Ctrl+Enter toggle 开关，没有任何自动行为。 */
        return 0;

    case WM_MOVE: {
        /* 位置变化 → 存 ini（防抖 1s） */
        static DWORD lastSaveM = 0;
        DWORD now = GetTickCount();
        if (now - lastSaveM > 1000) {
            RECT wr; GetWindowRect(hwnd, &wr);
            WCHAR val[64];
            _snwprintf(val, 64, L"%d,%d,%d,%d", wr.left, wr.top, wr.right - wr.left, wr.bottom - wr.top);
            WritePrivateProfileStringW(L"window", L"pos", val, g_iniPath);
            lastSaveM = now;
        }
        break;
    }

    case WM_NCHITTEST: {
        POINT pt = {GET_X_LPARAM(lp), GET_Y_LPARAM(lp)};
        ScreenToClient(hwnd, &pt);
        RECT rc; GetClientRect(hwnd, &rc);
        int W = rc.right, H = rc.bottom;
        int e = 5;

        int edgeHit = 0;
        if (pt.x <= e) edgeHit |= 1;
        if (pt.x >= W - e) edgeHit |= 2;
        if (pt.y <= e) edgeHit |= 4;
        if (pt.y >= H - e) edgeHit |= 8;

        if (edgeHit == 5) return HTTOPLEFT;
        if (edgeHit == 6) return HTTOPRIGHT;
        if (edgeHit == 9) return HTBOTTOMLEFT;
        if (edgeHit == 10) return HTBOTTOMRIGHT;
        if (edgeHit & 1) return HTLEFT;
        if (edgeHit & 2) return HTRIGHT;
        if (edgeHit & 4) return HTTOP;
        if (edgeHit & 8) return HTBOTTOM;

        /* Tab 命中：g_tabRects 精确命中，但 PaintPanel 可能还没跑（全是零）→
         * 这时 fallback 分段均分（xcur≈PANEL_PAD+100，gap≈8）*/
        if (pt.y < TITLE_H) {
            BOOL hit = FALSE;
            for (int i = 0; i < g_tabCount && i < TAB_COUNT; ++i) {
                if (pt.x >= g_tabRects[i].left && pt.x <= g_tabRects[i].right &&
                    pt.y >= g_tabRects[i].top  && pt.y <= g_tabRects[i].bottom) {
                    hit = TRUE; break;
                }
            }
            if (!hit) {
                /* fallback 分段均分：xcur=PANEL_PAD+100（"聊天"label 宽）+ 几个 gap
                 * 简化：从 PANEL_PAD+80 开始，按 5 段均分 */
                int xcur = PANEL_PAD + 80;
                int tabAreaW = W - xcur - PANEL_PAD;
                int segW = tabAreaW / TAB_COUNT;
                int idx = (pt.x - xcur) / segW;
                if (idx >= 0 && idx < TAB_COUNT && pt.x >= xcur && pt.x <= (xcur + TAB_COUNT*segW)) {
                    hit = TRUE;
                }
            }
            if (hit) return HTCLIENT;
            return HTCAPTION;
        }
        break;
    }

    case WM_ERASEBKGND:
        return 1;

    case WM_PAINT: {
        /* 标准 BeginPaint —— 放弃 UpdateLayeredWindow（残影根因：
         * GDI FillRect/TextOut 会把 alpha 强制改成 255，局部变成不透明）
         * 用窗口级 SetLayeredWindowAttributes LWA_ALPHA 整体 20% 最可靠。 */
        PAINTSTRUCT ps;
        HDC hdc = BeginPaint(hwnd, &ps);
        RECT rc; GetClientRect(hwnd, &rc);
        /* 每次重绘都先完整擦除背景！残影根因 = 没擦干净！ */
        HBRUSH bg = CreateSolidBrush(COL_PANEL_BG);
        FillRect(hdc, &rc, bg);
        DeleteObject(bg);
        PaintPanel(hwnd, hdc);
        EndPaint(hwnd, &ps);
        return 0;
    }

    case WM_SIZE: {
        /* 输入框/ComboBox 跟随新尺寸 + 存位置大小 */
        int W = LOWORD(lp), H = HIWORD(lp);
        int inputY = H - INPUT_H - PANEL_PAD;
        int comboW = 0;

        /* 防抖 1 秒存 ini */
        static DWORD lastSaveS = 0;
        DWORD now = GetTickCount();
        if (now - lastSaveS > 1000 && W > 50 && H > 50) {
            RECT wr; GetWindowRect(hwnd, &wr);
            WCHAR val[64];
            _snwprintf(val, 64, L"%d,%d,%d,%d", wr.left, wr.top, wr.right - wr.left, wr.bottom - wr.top);
            WritePrivateProfileStringW(L"window", L"pos", val, g_iniPath);
            lastSaveS = now;
        }
        if (g_hCombo && IsWindowVisible(g_hCombo)) comboW = 140;
        if (g_hEdit)
            SetWindowPos(g_hEdit, NULL,
                         PANEL_PAD + comboW + 6, inputY + 4,
                         W - 2 * PANEL_PAD - comboW - 12, INPUT_H - 8,
                         SWP_NOZORDER | SWP_NOACTIVATE);
        if (g_hCombo && IsWindowVisible(g_hCombo))
            SetWindowPos(g_hCombo, NULL,
                         PANEL_PAD, inputY + 4,
                         comboW - 6, INPUT_H - 8,
                         SWP_NOZORDER | SWP_NOACTIVATE);
        /* 窗口大小变了 → 强制同步重绘整个面板，按新尺寸重算 g_tabRects。
         * 只 InvalidateRect 的话，resize 后立刻点击会用到旧命中区 → 偏移。 */
        g_contentH = 0;   /* 清高度缓存 */
        InvalidateRect(hwnd, NULL, FALSE);
        UpdateWindow(hwnd);   /* WM_SIZE 在 UI 线程，同步派发 WM_PAINT 安全 */
        return 0;
    }

    case WM_APP_CHATLINE:
        PullChatLines();
        return 0;

    case WM_APP_CHATTR:
        /* 翻译完成：InvalidatePanel 强制重绘（PaintPanel 会重新算 g_contentH） */
        g_contentH = 0;   /* 清缓存，让 PaintPanel 重算 */
        InvalidatePanel();
        return 0;

    case WM_MOUSEWHEEL: {
        TabBuf *b = &g_tabs[g_curTab == TAB_ALL ? TAB_ALL : g_curTab];
        int d = GET_WHEEL_DELTA_WPARAM(wp);
        int maxS = g_contentH > g_chatAreaH ? g_contentH - g_chatAreaH : 0;
        /* Windows 习惯：向上滚(wheel>0)→看更旧(scroll增大)，向下滚(wheel<0)→看更新(scroll减小)
         * 之前是 -= 搞反了，像 Mac 自然滚动！ */
        b->scroll += (d / WHEEL_DELTA) * 48;
        if (b->scroll < 0) b->scroll = 0;
        if (b->scroll > maxS) b->scroll = maxS;
        InvalidatePanel();
        return 0;
    }

    case WM_LBUTTONDOWN: {
        POINT pt = {GET_X_LPARAM(lp), GET_Y_LPARAM(lp)};
        int hitTab = -1;

        /* 双重命中：先 g_tabRects，失败 fallback 分段均分 */
        if (pt.y < TITLE_H) {
            for (int i = 0; i < g_tabCount && i < TAB_COUNT; ++i) {
                if (pt.x >= g_tabRects[i].left && pt.x <= g_tabRects[i].right &&
                    pt.y >= g_tabRects[i].top  && pt.y <= g_tabRects[i].bottom) { hitTab = i; break; }
            }
            if (hitTab < 0) {
                RECT rc2; GetClientRect(hwnd, &rc2);
                int W2 = rc2.right;
                int xcur = PANEL_PAD + 80;
                int segW = (W2 - xcur - PANEL_PAD) / TAB_COUNT;
                int idx = (pt.x - xcur) / segW;
                if (idx >= 0 && idx < TAB_COUNT && pt.x >= xcur) hitTab = idx;
            }
        }

        if (hitTab >= 0) {
            ChatLog(L"LButton: hitTab=%d curTab=%d (g_tabCount=%d)", hitTab, g_curTab, g_tabCount);
            if (hitTab != g_curTab) {
                SwitchTab(hitTab, TRUE);
            }
            SetFocus(g_hEdit);
            return 0;
        }

        /* 命中消息行（私聊 Tab 点消息自动切回复对象）→ 不触发拖拽 */
        BOOL hitMsgRow = FALSE;
        if (g_curTab == TAB_WHISPER) {
            for (int i = 0; i < g_rowCount; ++i) {
                if (PtInRect(&g_rows[i].rc, pt)) { hitMsgRow = TRUE; break; }
            }
        }

        if (hitMsgRow) {
            for (int i = 0; i < g_rowCount; ++i) {
                if (PtInRect(&g_rows[i].rc, pt)) {
                    int idx = g_rows[i].index;
                    WCHAR sender[MAX_REPLY];
                    BOOL out = FALSE;
                    EnterCriticalSection(&g_msgLock);
                    if (idx >= 0 && idx < g_tabs[TAB_WHISPER].count) {
                        Msg *m = TabAt(TAB_WHISPER, idx);
                        out = (m->out == 1);
                        wcsncpy(sender, m->sender, MAX_REPLY - 1);
                        sender[MAX_REPLY - 1] = 0;
                    }
                    LeaveCriticalSection(&g_msgLock);
                    if (!out && sender[0]) {
                        wcsncpy(g_replyTo, sender, MAX_REPLY - 1);
                        g_replyTo[MAX_REPLY - 1] = 0;
                        if (g_hCombo) {
                            int ci = SendMessageW(g_hCombo, CB_FINDSTRINGEXACT, -1, (LPARAM)sender);
                            if (ci != CB_ERR) SendMessageW(g_hCombo, CB_SETCURSEL, ci, 0);
                        }
                        SetStatus(L"回复 %ls", g_replyTo);
                    }
                    SetFocus(g_hEdit);
                    return 0;
                }
            }
        }

        /* 中间/消息区域按住 → 记录起始点 + SetCapture 捕获鼠标 → WM_MOUSEMOVE 触发拖拽 */
        if (1 /* simplified: always active */) {
            g_dragStartPt = pt;
            g_dragging = FALSE;
            SetCapture(hwnd);
        }
        SetFocus(g_hEdit);
        return 0;
    }

    case WM_MOUSEMOVE: {
        if (!g_dragging && 1 /* simplified: always active */ && (wp & MK_LBUTTON)) {
            POINT pt = {GET_X_LPARAM(lp), GET_Y_LPARAM(lp)};
            /* 移动距离 > 5px → 触发拖拽 */
            int dx = pt.x - g_dragStartPt.x;
            int dy = pt.y - g_dragStartPt.y;
            if (abs(dx) + abs(dy) > 5) {
                g_dragging = TRUE;
                /* 让 HTCAPTION 拖窗——发个 WM_NCLBUTTONDOWN HTCLIENT 不行，直接用 API */
                /* 其实 SetCursor + DefWindowProcW 能处理 HTCAPTION，但中间区域 HTCLIENT 不行。
                 * 简单方法：用 DefWindowProcW 处理 HTCAPTION 等价的移动： */
                POINT screenPt = pt;
                ClientToScreen(hwnd, &screenPt);
                /* 激活窗口 */
                SetForegroundWindow(hwnd);
                /* 触发 DragWindow */
                ReleaseCapture();
                g_dragging = FALSE;   /* HTCAPTION 会接管拖拽 */
                /* 让系统处理 HTCAPTION 拖拽 */
                POINT fake = screenPt;
                LRESULT r = SendMessageW(hwnd, WM_NCHITTEST, 0, MAKELPARAM(fake.x, fake.y));
                if (r == HTCAPTION) {
                    PostMessageW(hwnd, WM_NCLBUTTONDOWN, HTCAPTION, MAKELPARAM(fake.x, fake.y));
                } else {
                    /* 刚才 WM_NCHITTEST 没返回 HTCAPTION（中间区域返回 HTCLIENT）
                     * 手动发 WM_NCLBUTTONDOWN HTCAPTION 让系统开始拖 */
                    PostMessageW(hwnd, WM_NCLBUTTONDOWN, HTCAPTION, MAKELPARAM(fake.x, fake.y));
                }
                return 0;
            }
        }
        return 0;
    }

    case WM_LBUTTONUP:
        if (g_dragging) g_dragging = FALSE;
        if (GetCapture() == hwnd) ReleaseCapture();
        return 0;

    case WM_CTLCOLOREDIT: {
        HDC hdc = (HDC)wp;
        SetTextColor(hdc, COL_TEXT);
        SetBkColor(hdc, COL_EDIT_BG);
        static HBRUSH eb = NULL;
        if (!eb) eb = CreateSolidBrush(COL_EDIT_BG);
        return (LRESULT)eb;
    }

    case WM_CTLCOLORLISTBOX: {
        HDC hdc = (HDC)wp;
        SetTextColor(hdc, COL_TEXT);
        SetBkColor(hdc, COL_PANEL_BG);
        static HBRUSH lb = NULL;
        if (!lb) lb = CreateSolidBrush(COL_PANEL_BG);
        return (LRESULT)lb;
    }

    case WM_CTLCOLORSTATIC: {
        /* Tab 按钮、分组标签等静态控件 —— 背景改成深色消掉白块 */
        HDC hdc = (HDC)wp;
        SetTextColor(hdc, COL_TEXT);
        SetBkColor(hdc, COL_PANEL_BG);
        SetBkMode(hdc, TRANSPARENT);  /* 文字背景透明，让下面的 Panel 深蓝露出来 */
        static HBRUSH sb = NULL;
        if (!sb) sb = CreateSolidBrush(COL_PANEL_BG);
        return (LRESULT)sb;
    }

    case WM_COMMAND:
        if (LOWORD(wp) == 1001 && HIWORD(wp) == CBN_SELCHANGE) {
            /* Guard: 下拉还在弹起中（用户正在浏览），等收起后再处理 */
            if (SendMessageW(g_hCombo, CB_GETDROPPEDSTATE, 0, 0))
                return 0;

            /* ComboBox 选中变化 → 输入框自动补 /r 好友名 前缀 */
            int idx = (int)SendMessageW(g_hCombo, CB_GETCURSEL, 0, 0);
            if (idx != CB_ERR) {
                WCHAR buf[MAX_REPLY];
                buf[0] = 0;
                SendMessageW(g_hCombo, CB_GETLBTEXT, idx, (LPARAM)buf);
                if (buf[0]) {
                    /* Guard: 选的和上一次一样 + 输入框已经有正确前缀 → 跳过 */
                    WCHAR cur[4096];
                    int n = GetWindowTextW(g_hEdit, cur, 4095);
                    cur[n > 0 ? n : 0] = 0;

                    /* 输入框已经是 "/r buf " 开头 → 跳过（避免反复触发） */
                    WCHAR wantPrefix[256];
                    _snwprintf(wantPrefix, 256, L"/r %ls ", buf);
                    if (_wcsnicmp(cur, wantPrefix, wcslen(wantPrefix)) == 0 &&
                        wcscmp(g_replyTo, buf) == 0) {
                        /* 完全一样 → 不做任何事 */
                        return 0;
                    }

                    /* 更新 g_replyTo（记录当前选中） */
                    wcsncpy(g_replyTo, buf, MAX_REPLY - 1);
                    g_replyTo[MAX_REPLY - 1] = 0;
                    SetStatus(L"回复 %ls", g_replyTo);

                    /* 输入框补 /r 好友名 前缀 —— 先去掉旧前缀再拼新的 */
                    int skip = DetectCommandPrefix(cur, NULL, 0);
                    const WCHAR *body = cur + skip;

                    WCHAR newText[4096];
                    _snwprintf(newText, 4096, L"/r %ls %ls", buf, body);
                    SetEditText(newText);
                    ++g_gen;
                    g_showingTr = FALSE;
                    InvalidatePanel();
                }
            }
            return 0;
        }
        if (HIWORD(wp) == EN_CHANGE && (HWND)lp == g_hEdit) {
            if (!g_selfChange) {
                ++g_gen;
                g_showingTr = FALSE;
                g_sendPending = FALSE;
                /* 草稿随当前 Tab 自动更新：每次输入变化同步保存一份 */
                {
                    int n;
                    WCHAR cur[MAX_DRAFT];
                    n = GetWindowTextW(g_hEdit, cur, MAX_DRAFT - 1);
                    cur[n > 0 ? n : 0] = 0;
                    wcsncpy(g_drafts[g_curTab], cur, MAX_DRAFT - 1);
                    g_drafts[g_curTab][MAX_DRAFT - 1] = 0;
                }
                InvalidatePanel();
            }
            return 0;
        }
        break;

    case WM_APP_TRDONE: {
        WCHAR dst[4096], snap[4096], fullDst[4096];
        BOOL fresh, ok;

        EnterCriticalSection(&g_trLock);
        fresh = (g_doneGen == g_gen && g_dstText[0]);
        ok = g_doneOk;
        wcsncpy(dst,  g_dstText, 4095); dst[4095]  = 0;
        wcsncpy(snap, g_srcText, 4095); snap[4095] = 0;
        LeaveCriticalSection(&g_trLock);

        /* 拼回命令前缀 */
        if (g_trPrefix[0]) {
            _snwprintf(fullDst, 4096, L"%ls%ls", g_trPrefix, dst);
        } else {
            wcscpy(fullDst, dst);
        }

        if (g_sendPending) {
            g_sendPending = FALSE;
            if (fresh && ok) {
                SetEditText(fullDst);
                wcsncpy(g_shownTrText, fullDst, 4095); g_shownTrText[4095] = 0;
                g_showingTr = TRUE;
                PerformSend(g_pendCh, g_pendRec, fullDst);
            } else {
                SetStatus(L"翻译失败，未发送");
            }
            InvalidatePanel();
            return 0;
        }

        if (g_active && fresh && !g_showingTr && !IsComposing()) {
            WCHAR now[4096];
            int n = GetWindowTextW(g_hEdit, now, 4095);
            now[n > 0 ? n : 0] = 0;
            if (wcscmp(now, snap) == 0) {
                SetEditText(fullDst);
                wcsncpy(g_shownTrText, fullDst, 4095); g_shownTrText[4095] = 0;
                g_showingTr = TRUE;
            }
        }
        InvalidatePanel();
        return 0;
    }

    default:
        break;
    }
    return DefWindowProcW(hwnd, msg, wp, lp);
}

/* ------------------------------------------------------------------ */
/* Lua 覆盖层桥接：snapshot(输出) + command(输入)                       */
/* 文件放在 ini 同目录（= ChaosGame\Config\，与 chat-debug.log 同目录）。*/
/* 这样 TEMP/TMP 未定义时也能工作，且路径稳定可预期。                    */
/* ------------------------------------------------------------------ */
static WCHAR g_bridgeDir[MAX_PATH] = L".";
static DWORD g_bridgeSnapTick = 0;
static SRWLOCK g_bridgeLock = SRWLOCK_INIT;
/* 上一次写出的快照内容指纹：内容没变化时跳过写盘，大幅降低硬盘 IO。 */
static WCHAR *g_lastSnapBuf = NULL;
static int    g_lastSnapLen = 0;

static void BridgeInit(void)
{
    /* 路径优先级（从最可靠到最兜底）：
     *   1) ini 同目录（与 chat-debug.log 同目录）——最稳，不依赖任何环境变量
     *   2) GetEnvironmentVariableW("TEMP")  ——直接读进程环境块（HKCU\Environment 缺失
     *      时仍能拿到系统合并值；比 GetTempPathW 更可预期）
     *   3) GetEnvironmentVariableW("TMP")  ——同上
     *   4) GetTempPathW()                  ——WIN32 通用兜底（内部按 TEMP→TMP→USERPROFILE→
     *      Windows 目录探测，HKCU\Environment 缺 TEMP 时可能落到 C:\Windows）
     *   5) 当前目录 "."
     *
     * LoadConfig() 在 DllMain 里先于本函数调用，g_iniPath 已就绪。 */
    WCHAR tmp[MAX_PATH];
    DWORD n;

    /* 1) ini 同目录 */
    if (g_iniPath[0]) {
        const WCHAR *s = wcsrchr(g_iniPath, L'\\');
        if (s) {
            int dn = (int)(s - g_iniPath);
            if (dn > 0 && dn < MAX_PATH) {
                memcpy(g_bridgeDir, g_iniPath, (size_t)dn * sizeof(WCHAR));
                g_bridgeDir[dn] = 0;
                return;
            }
        }
    }

    /* 2) GetEnvironmentVariableW("TEMP") ——进程环境块直读，HKCU\Environment 缺失也能用 */
    n = GetEnvironmentVariableW(L"TEMP", tmp, MAX_PATH);
    if (n > 0 && n < MAX_PATH) {
        memcpy(g_bridgeDir, tmp, (size_t)n * sizeof(WCHAR));
        g_bridgeDir[n] = 0;
        size_t m = wcslen(g_bridgeDir);
        if (m > 0 && g_bridgeDir[m - 1] == L'\\') g_bridgeDir[m - 1] = 0;
        return;
    }

    /* 3) GetEnvironmentVariableW("TMP") */
    n = GetEnvironmentVariableW(L"TMP", tmp, MAX_PATH);
    if (n > 0 && n < MAX_PATH) {
        memcpy(g_bridgeDir, tmp, (size_t)n * sizeof(WCHAR));
        g_bridgeDir[n] = 0;
        size_t m = wcslen(g_bridgeDir);
        if (m > 0 && g_bridgeDir[m - 1] == L'\\') g_bridgeDir[m - 1] = 0;
        return;
    }

    /* 4) GetTempPathW ——WIN32 通用兜底（可能落到 C:\Windows） */
    if (GetTempPathW(MAX_PATH, tmp) > 0) {
        n = wcslen(tmp);
        if (n > 0 && n < MAX_PATH) {
            memcpy(g_bridgeDir, tmp, (size_t)n * sizeof(WCHAR));
            g_bridgeDir[n] = 0;
            size_t m = wcslen(g_bridgeDir);
            if (m > 0 && g_bridgeDir[m - 1] == L'\\') g_bridgeDir[m - 1] = 0;
            return;
        }
    }

    /* 5) 最后兜底：当前目录 "." */
    wcscpy(g_bridgeDir, L".");
}

static void BridgePath(const WCHAR *name, WCHAR *out, int cap)
{
    _snwprintf(out, cap, L"%ls\\%ls", g_bridgeDir, name);
}

/* UTF-8 写入（SNprintf 后用 WideCharToMultiByte） */
static void WriteUtf8Line(HANDLE h, const WCHAR *s)
{
    char buf[16384];
    int n = WideCharToMultiByte(CP_UTF8, 0, s, -1, buf, (int)sizeof(buf), NULL, NULL);
    DWORD dummy = 0;
    if (n > 1) WriteFile(h, buf, (DWORD)(n - 1), &dummy, NULL);
    WriteFile(h, "\n", 1, &dummy, NULL);
}

/* 把快照内容拼成 WCHAR 缓冲（便于和上一次比对指纹）。
 * 面板关闭（F3 HIDE）时只写状态行，省掉全量聊天记录，大幅降低 IO。 */
static int BuildSnapshot(WCHAR *out, int cap)
{
    int p = 0;
    #define APPEND_LINE(...) do { \
        int _w = _snwprintf(out + p, cap - p, __VA_ARGS__); \
        if (_w > 0) { p += _w; if (p < cap) out[p++] = L'\n'; } \
    } while (0)

    /* 第一行固定格式版本号 */
    APPEND_LINE(L"# ver 1");

    /* P|<桥接目录绝对路径>：告知 Lua 权威路径，用于锁定后续读写位置。
     * 即使 TEMP/TMP 未定义，Lua 也能从这行拿到和 C 一致的目录。 */
    APPEND_LINE(L"P|%ls", g_bridgeDir);

    if (!g_luaVisible) {
        /* 面板关着：仍写完整聊天快照（F3 打开后能看到历史），但靠内容指纹去重：
         * 没新消息时内容不变，跳过写盘 → IO 接近 0；有新消息时内容变了才写一次。
         * 不再精简掉 M| 行，避免 F3 打开后聊天历史短暂消失。 */
    }

    /* 面板开着：写完整快照 */
    int t, i;
    EnterCriticalSection(&g_msgLock);
    for (t = 0; t < TAB_COUNT; ++t) {
        TabBuf *b = &g_tabs[t];
        for (i = 0; i < b->count; ++i) {
            Msg *m = TabAt(t, i);
            const WCHAR *shown = (m->trState == 2 && m->tr[0]) ? m->tr : m->text;
            /* 写 1..5，与 Lua 的 cur_tab 一致 */
            APPEND_LINE(L"M|%d|%d|%d|%ls|%ls|%ls|%d",
                       t + 1, (int)m->id, m->out ? 1 : 0, m->sender, m->target, shown, m->trState);
        }
    }
    LeaveCriticalSection(&g_msgLock);

    /* 私聊对象列表：W|名字，供 Lua 画下拉 */
    EnterCriticalSection(&g_msgLock);
    for (i = 0; i < g_whisperRecentCount && i < MAX_WHISPER_RECENT; ++i) {
        APPEND_LINE(L"W|%ls", g_whisperRecent[i]);
    }
    LeaveCriticalSection(&g_msgLock);

    /* S|<active 0/1>|<visible 0/1>|<curTab 1..5> */
    APPEND_LINE(L"S|%d|%d|%d",
               g_active ? 1 : 0, g_luaVisible ? 1 : 0, g_curTab + 1);

    /* 翻译接口候选列表：T|<activeKey>|key:label:filled|... */
    {
        WCHAR tline[2048];
        int tp = 0;
        int w;
        w = _snwprintf(tline + tp, 2048 - tp, L"T|%ls|", g_trActiveKeyW);
        if (w > 0) tp += w;
        EnterCriticalSection(&g_trListLock);
        for (i = 0; i < g_trProviderCount && tp < 2000; ++i) {
            WCHAR lbl[64];
            wcsncpy(lbl, g_trProviders[i].label, 63); lbl[63] = 0;
            for (WCHAR *c = lbl; *c; ++c) if (*c == L'|') *c = L'｜';
            w = _snwprintf(tline + tp, 2048 - tp, L"%ls:%ls:%d%s",
                           g_trProviders[i].key, lbl,
                           g_trProviders[i].filled ? 1 : 0,
                           (i + 1 < g_trProviderCount) ? L"|" : L"");
            if (w > 0) tp += w;
        }
        LeaveCriticalSection(&g_trListLock);
        if (tp > 0) { tline[tp] = 0; APPEND_LINE(L"%ls", tline); }
    }
    #undef APPEND_LINE
    return p;
}

static void PublishSnapshot(void)
{
    WCHAR path[MAX_PATH];
    HANDLE h;
    WCHAR buf[40960];   /* 快照缓冲（~40K WCHAR = 80KB，够装全量） */
    int len;
    if (GetTickCount() - g_bridgeSnapTick < 150) return;   /* ~7 Hz 节流 */
    g_bridgeSnapTick = GetTickCount();

    AcquireSRWLockExclusive(&g_bridgeLock);

    /* 拼内容 + 和上一次指纹比对：没变就跳过写盘（大幅降 IO） */
    len = BuildSnapshot(buf, (int)(sizeof(buf)/sizeof(buf[0])) - 1);
    if (len == g_lastSnapLen && g_lastSnapBuf &&
        memcmp(buf, g_lastSnapBuf, (size_t)len * sizeof(WCHAR)) == 0) {
        ReleaseSRWLockExclusive(&g_bridgeLock);
        return;
    }
    /* 内容变了：更新指纹并写盘 */
    {
        WCHAR *nb = (WCHAR*)realloc(g_lastSnapBuf, (size_t)(len + 1) * sizeof(WCHAR));
        if (nb) {
            g_lastSnapBuf = nb;
            memcpy(g_lastSnapBuf, buf, (size_t)len * sizeof(WCHAR));
            g_lastSnapBuf[len] = 0;
            g_lastSnapLen = len;
        }
    }

    BridgePath(L"paladins_ime_snapshot.txt", path, MAX_PATH);
    /* 去掉 FILE_FLAG_WRITE_THROUGH：让 OS 缓存写盘，避免每次都强制刷盘放大 IO。 */
    h = CreateFileW(path, GENERIC_WRITE, FILE_SHARE_READ, NULL, CREATE_ALWAYS,
                    FILE_ATTRIBUTE_NORMAL, NULL);
    if (h == INVALID_HANDLE_VALUE) { ReleaseSRWLockExclusive(&g_bridgeLock); return; }

    /* 把 WCHAR 缓冲转 UTF-8 逐行写出 */
    {
        WCHAR *p = buf;
        WCHAR *end = buf + len;
        while (p < end) {
            WCHAR *nl = p;
            while (nl < end && *nl != L'\n') ++nl;
            WCHAR save = *nl; *nl = 0;
            WriteUtf8Line(h, p);
            *nl = save;
            p = nl + 1;
        }
    }
    CloseHandle(h);

    /* 同时把桥接目录路径写到一个"指路文件" paladins_ime_bridge.txt。
     * Lua 沙箱可能不允许 ffi.load("kernel32")，无法自己推导 Config 目录；
     * 这个指路文件让 Lua 在 TEMP/cwd 等任意位置都能找到桥接目录。
     * 文件内容只有一行：桥接目录绝对路径。 */
    {
        static DWORD lastBridgeTick = 0;
        /* 指路文件只在启动时写一次（或路径变化时），不随每帧快照写盘。 */
        if (GetTickCount() - lastBridgeTick > 5000 || lastBridgeTick == 0) {
            lastBridgeTick = GetTickCount();
            /* 写到 ini 同目录 */
            BridgePath(L"paladins_ime_bridge.txt", path, MAX_PATH);
            HANDLE hb = CreateFileW(path, GENERIC_WRITE, FILE_SHARE_READ, NULL,
                                     CREATE_ALWAYS, FILE_ATTRIBUTE_NORMAL, NULL);
            if (hb != INVALID_HANDLE_VALUE) {
                WriteUtf8Line(hb, g_bridgeDir);
                CloseHandle(hb);
            }
            /* 同时写到 TEMP（兜底，Lua 从 TEMP 也能找到） */
            WCHAR tmp[MAX_PATH];
            if (GetEnvironmentVariableW(L"TEMP", tmp, MAX_PATH) > 0 ||
                GetEnvironmentVariableW(L"TMP", tmp, MAX_PATH) > 0 ||
                GetTempPathW(MAX_PATH, tmp) > 0) {
                size_t tn = wcslen(tmp);
                if (tn > 0 && tn < MAX_PATH) {
                    if (tmp[tn-1] == L'\\') tmp[tn-1] = 0;
                    _snwprintf(path, MAX_PATH, L"%ls\\paladins_ime_bridge.txt", tmp);
                    hb = CreateFileW(path, GENERIC_WRITE, FILE_SHARE_READ, NULL,
                                     CREATE_ALWAYS, FILE_ATTRIBUTE_NORMAL, NULL);
                    if (hb != INVALID_HANDLE_VALUE) {
                        WriteUtf8Line(hb, g_bridgeDir);
                        CloseHandle(hb);
                    }
                }
            }
        }
    }
    ReleaseSRWLockExclusive(&g_bridgeLock);
}

/* 读取命令文件；命令在 Lua 侧写完即改名，这里读完后删除。
 * 格式（UTF-8，每行）：
 *   SEND|channel(3/4/6/0)|recipient|text
 *   TRANSLATE|text        -> 结果写 paladins_ime_result.txt
 *   TAB|index
 */
static void ProcessBridgeCommands(void)
{
    WCHAR path[MAX_PATH];
    HANDLE h;
    char data[65536];
    DWORD got = 0, off = 0;
    BridgePath(L"paladins_ime_command.txt", path, MAX_PATH);
    h = CreateFileW(path, GENERIC_READ, FILE_SHARE_READ | FILE_SHARE_WRITE, NULL,
                    OPEN_EXISTING, FILE_ATTRIBUTE_NORMAL, NULL);
    if (h == INVALID_HANDLE_VALUE) return;
    if (!ReadFile(h, data, (DWORD)sizeof(data) - 1, &got, NULL)) got = 0;
    CloseHandle(h);
    DeleteFileW(path);
    data[got] = 0;

    while (off < got) {
        char *e = strchr(data + off, '\n');
        WCHAR line[8192];
        char *src = data + off;
        size_t len = e ? (size_t)(e - src) : strlen(src);
        if (e) *e = 0;
        if (len > 0) {
            int n = MultiByteToWideChar(CP_UTF8, 0, src, (int)len, line, 8191);
            line[n > 0 ? n : 0] = 0;
            if (_wcsnicmp(line, L"SEND|", 5) == 0) {
                WCHAR chS[32] = {0}, rec[MAX_REPLY] = {0}, body[MAX_DRAFT] = {0};
                WCHAR *p1, *p2;
                int ch;
                wcsncpy(chS, line + 5, 31);
                p1 = wcschr(line + 5, L'|');
                p2 = p1 ? wcschr(p1 + 1, L'|') : NULL;
                if (p1 && p2) {
                    wcsncpy(rec, p1 + 1, MAX_REPLY - 1); rec[MAX_REPLY - 1] = 0;
                    wcsncpy(body, p2 + 1, MAX_DRAFT - 1); body[MAX_DRAFT - 1] = 0;
                    ch = _wtoi(chS);
                    /* Lua 传的是 1..5 的 Tab 序号，映射到 DLL 实际频道 */
                    if (ch >= 1 && ch <= TAB_COUNT) {
                        switch (ch) {
                        case 1: ch = 7; break;                    /* 系统/全局 */
                        case 2: ch = ChatChannelParty(); break;   /* 组队 */
                        case 3: ch = ChatChannelTeam(); break;    /* 队伍 */
                        case 4: ch = ChatChannelWhisper(); break; /* 私聊 */
                        case 5: ch = ChatChannelTeam(); break;    /* 综合默认走队伍 */
                        }
                    }
                    if (body[0]) {
                        ChatSend(ch, rec, body);
                    }
                }
            } else if (_wcsnicmp(line, L"TAB|", 4) == 0) {
                int idx = _wtoi(line + 4) - 1;   /* Lua 传 1..5 */
                if (idx >= 0 && idx < TAB_COUNT && idx != g_curTab) SwitchTab(idx, FALSE);
            } else if (_wcsnicmp(line, L"CLEAR|", 6) == 0) {
                /* Lua 清屏：清空所有 Tab 消息缓冲，快照重载也不会回填 */
                int t;
                EnterCriticalSection(&g_msgLock);
                for (t = 0; t < TAB_COUNT; ++t) {
                    g_tabs[t].head = 0;
                    g_tabs[t].count = 0;
                    g_tabs[t].lastId = 0;
                    g_tabs[t].scroll = 0;
                    g_tabs[t].unread = 0;
                    g_tabs[t].dirty = TRUE;
                }
                LeaveCriticalSection(&g_msgLock);
                InvalidatePanel();
                g_bridgeSnapTick = 0;   /* 立刻发一版空快照给 Lua */
                ChatLog(L"clear: all tabs emptied");
            } else if (_wcsnicmp(line, L"REPLYTO|", 8) == 0) {
                /* Lua 私聊下拉选中对象 → 设置回复目标，并把 "/r 名字 " 前缀填进 EDIT。
                 * 这样用户接着输入正文，回车时 SendCurrent 走 /r 分支：
                 *   rec = g_replyTo，body = 正文 → PerformSend 拼 "/r 名字 正文"。
                 * 若用户已输入了正文则保留，只替换/插入前缀，避免丢字。 */
                wcsncpy(g_replyTo, line + 8, MAX_REPLY - 1);
                g_replyTo[MAX_REPLY - 1] = 0;
                if (g_hEdit && g_replyTo[0]) {
                    WCHAR cur[MAX_DRAFT], prefix[MAX_REPLY + 4];
                    const WCHAR *body = L"";
                    int n = GetWindowTextW(g_hEdit, cur, MAX_DRAFT - 1);
                    cur[n > 0 ? n : 0] = 0;
                    /* 去掉已有的旧 /r /w /s 前缀及其名字 token，取出纯正文。
                     * 这些命令格式都是 "/x 名字 正文"，必须连名字一起跳过，
                     * 否则重选好友时会残留旧名字（/r 新名 旧名 正文）。 */
                    if (_wcsnicmp(cur, L"/r ", 3) == 0 || _wcsnicmp(cur, L"/w ", 3) == 0 ||
                        _wcsnicmp(cur, L"/s ", 3) == 0) {
                        const WCHAR *p = cur + 3;
                        const WCHAR *sp = wcschr(p, L' ');
                        if (sp && sp != p) {
                            body = sp + 1;
                            while (*body == L' ') ++body;
                        }
                        /* 只有 "/r 名字 " 没有正文 → body 保持空 */
                    } else if (cur[0]) {
                        body = cur;
                    }
                    _snwprintf(prefix, MAX_REPLY + 4, L"/r %ls ", g_replyTo);
                    {
                        WCHAR combined[MAX_DRAFT];
                        _snwprintf(combined, MAX_DRAFT, L"%ls%ls", prefix, body);
                        combined[MAX_DRAFT - 1] = 0;
                        g_selfChange = TRUE;
                        SetWindowTextW(g_hEdit, combined);
                        g_selfChange = FALSE;
                        {
                            int len = GetWindowTextLengthW(g_hEdit);
                            SendMessageW(g_hEdit, EM_SETSEL, len, len);
                        }
                    }
                }
                SetStatus(L"回复 %ls", g_replyTo);
            } else if (_wcsnicmp(line, L"EDIT|", 5) == 0) {
                /* Lua → C：ImGui 输入框占位矩形 x|y|w|h（相对游戏客户区）。
                 * ImGui 的 GetWindowPos 返回相对游戏客户区的坐标，顶层 EDIT 要屏幕坐标，
                 * 故用游戏窗口 ClientToScreen 转换。 */
                int x = 0, y = 0, w = 0, h = 0;
                if (swscanf(line + 5, L"%d|%d|%d|%d", &x, &y, &w, &h) == 4) {
                    /* 用稳定的游戏主窗口做客户区→屏幕转换；
                     * 不能用 g_gameRoot（来自当前焦点，可能是子窗口/外部窗口）。 */
                    HWND gameWin = g_luaEditScreenCoords ? NULL : GameRootForCoords();
                    POINT pt;
                    pt.x = x; pt.y = y;
                    if (gameWin && IsWindow(gameWin) && gameWin != g_hEdit)
                        ClientToScreen(gameWin, &pt);
                    g_luaEditX = pt.x; g_luaEditY = pt.y;
                    g_luaEditW = w; g_luaEditH = h;
                    g_luaEditSeen = TRUE;
                    g_luaEditTick = GetTickCount();
                    /* 激活态下实时跟随 ImGui 输入框位置 */
                    if (g_active) LuaEditShow(TRUE);
                }
            } else if (_wcsnicmp(line, L"SETTRANSL|", 10) == 0) {
                /* Lua → C：实时切换翻译接口。
                 * 格式：SETTRANSL|provider_key
                 * 1) 校验 key 在候选列表里且 filled=TRUE；
                 * 2) 调 ApplyTrProviderKey 切换 g_trProvider；
                 * 3) 写回 ini [translate] provider= 行（下次启动保持）；
                 * 4) 清空翻译缓存，让下一次翻译用新接口。 */
                WCHAR key[40] = L"";
                wcsncpy(key, line + 10, 39); key[39] = 0;
                /* 去掉可能的尾部空白 */
                size_t kl = wcslen(key);
                while (kl > 0 && (key[kl-1] == L' ' || key[kl-1] == L'\t' ||
                                  key[kl-1] == L'\r' || key[kl-1] == L'\n')) {
                    key[--kl] = 0;
                }
                if (kl > 0) {
                    BOOL ok = FALSE;
                    EnterCriticalSection(&g_trListLock);
                    for (int i = 0; i < g_trProviderCount; ++i) {
                        if (!_wcsicmp(g_trProviders[i].key, key) && g_trProviders[i].filled) {
                            ok = TRUE;
                            break;
                        }
                    }
                    LeaveCriticalSection(&g_trListLock);
                    if (ok && ApplyTrProviderKey(key)) {
                        /* 写回 ini 的 provider= 行（不写 url/key，保留用户原配置） */
                        WritePrivateProfileStringW(L"translate", L"provider",
                                                   g_trActiveKeyW, g_iniPath);
                        /* 清空输入翻译缓存：g_srcText/g_dstText/g_doneGen 全清，
                         * 避免旧接口的译文被当成新接口的缓存命中。 */
                        EnterCriticalSection(&g_trLock);
                        g_srcText[0] = 0;
                        g_dstText[0] = 0;
                        g_doneGen = 0;
                        g_showingTr = FALSE;
                        g_shownTrText[0] = 0;
                        LeaveCriticalSection(&g_trLock);
                        /* 把所有 trState=2 的已翻译消息重置为 0（待重新翻译），
                         * 这样聊天流翻译线程会用新接口重翻历史消息。 */
                        EnterCriticalSection(&g_msgLock);
                        for (int t = 0; t < TAB_COUNT; ++t) {
                            TabBuf *b = &g_tabs[t];
                            for (int i = 0; i < b->count; ++i) {
                                Msg *m = TabAt(t, i);
                                if (m->trState == 2 || m->trState == 3) m->trState = 0;
                            }
                            b->dirty = TRUE;
                        }
                        LeaveCriticalSection(&g_msgLock);
                        if (g_chatTrEvt) SetEvent(g_chatTrEvt);
                        g_bridgeSnapTick = 0;   /* 立刻发新版快照给 Lua */
                        ChatLog(L"SETTRANSL: provider -> %ls", g_trActiveKeyW);
                        InvalidatePanel();
                    }
                }
            }
        }
        if (!e) break;
        off += len + 1;
    }
}

static LRESULT CALLBACK MsgWinProc(HWND hwnd, UINT msg, WPARAM wp, LPARAM lp)
{
    switch (msg) {
    case WM_HOTKEY:
        if (g_luaUi && wp == HOTKEY_F3) {
            /* F3：lua 模式切换整个面板显示（默认开=静默态聊天流）
             * 关闭时同时退出 EDIT 激活态 */
            g_luaVisible = !g_luaVisible;
            if (!g_luaVisible && g_active) LuaEditShow(FALSE);
            ChatLog(L"F3(lua): panel %s", g_luaVisible ? L"SHOW" : L"HIDE");
            return 0;
        }
        if (wp == HOTKEY_ID) {
            if (!g_hPanel) return 0;
            if (g_luaUi) {
                /* lua overlay 模式：Ctrl+Enter 只切换原生 EDIT 的激活/静默，
                 * ImGui 面板由 Lua 根据截图里的 open 状态自己显隐。 */
                if (!g_luaVisible) return 0;   /* 面板关着时不响应输入激活 */
                if (g_active) {
                    LuaEditShow(FALSE);
                    ChatLog(L"Ctrl+Enter(lua): EDIT deactivate → silent");
                } else {
                    LuaEditShow(TRUE);
                    ChatLog(L"Ctrl+Enter(lua): EDIT activate @ %d,%d %dx%d",
                            g_luaEditX, g_luaEditY, g_luaEditW, g_luaEditH);
                }
                return 0;
            }
            /* 传统 Win32 模式：Ctrl+Enter toggle 面板 */
            {
                BOOL wasVisible = IsWindowVisible(g_hPanel);
                if (wasVisible) {
                    /* 已开 → 关掉 */
                    if (g_active) HideOverlay(TRUE);   /* 先退出输入状态 */
                    SetChatWindowMode(FALSE);
                    ChatLog(L"Ctrl+Enter: HIDE panel");
                } else {
                    /* 已关 → 打开 + 激活输入 */
                    SetChatWindowMode(TRUE);
                    ActivateProxy();   /* CaptureGameFocus + AttachToGame + SetFocus */
                    ChatLog(L"Ctrl+Enter: SHOW panel + ActivateProxy");
                }
            }
        }
        return 0;
    case WM_APP_ACTIVATE:
        ActivateProxy();
        return 0;
    case WM_CTLCOLOREDIT:
        /* lua 模式：顶层 EDIT 的 owner 是本消息窗，这里给深色底白字 */
        if (g_luaUi && (HWND)lp == g_hEdit) {
            HDC hdc = (HDC)wp;
            SetTextColor(hdc, COL_TEXT);
            SetBkColor(hdc, COL_EDIT_BG);
            static HBRUSH leb = NULL;
            if (!leb) leb = CreateSolidBrush(COL_EDIT_BG);
            return (LRESULT)leb;
        }
        return 0;
    case WM_DESTROY:
        PostQuitMessage(0);
        return 0;
    }
    return DefWindowProcW(hwnd, msg, wp, lp);
}

/* ------------------------------------------------------------------ */
/* 建窗                                                                */
/* ------------------------------------------------------------------ */
static void CreateProxyWindow(void)
{
    g_hPanel = CreateWindowExW(
        WS_EX_TOOLWINDOW | WS_EX_LAYERED,   /* LAYERED 用于整体半透明 */
        kPanelClass, L"Paladins Chat",
        WS_POPUP,
        100, 100, g_width, g_height,
        NULL, NULL, g_hInst, NULL);
    if (!g_hPanel) { OutputDebugStringW(L"PaladinsIME: create panel failed\n"); return; }

    SetLayeredWindowAttributes(g_hPanel, 0, 200, LWA_ALPHA);  /* 提高不透明度：文字随之变亮 */

    /* 输入框 —— 无 3D 白边框（WS_BORDER/WS_EX_CLIENTEDGE 都不加）
     * lua 模式：顶层窗口（无父），坐标用屏幕坐标，覆盖对齐到 ImGui 输入框占位；
     *           这样 panel 隐藏时 EDIT 仍可独立显示，且不受 layered alpha 影响。
     * 传统模式：panel 子窗口，坐标相对客户区。 */
    if (g_luaUi) {
        /* WS_EX_NOACTIVATE：EDIT 拿键盘焦点但不抢游戏前台。
         * 抢前台会让画在游戏帧里的 ImGui 收不到鼠标（标签/拖动失效）+ 鼠标重影。
         * 键盘输入靠 AttachThreadInput + SetFocus 打通（见 LuaEditShow）。 */
        g_hEdit = CreateWindowExW(
            WS_EX_TOOLWINDOW | WS_EX_NOACTIVATE,
            L"EDIT", L"",
            WS_POPUP | WS_VISIBLE | ES_AUTOHSCROLL | ES_LEFT,
            0, 0, 400, INPUT_H,
            g_hMsgWin, NULL, g_hInst, NULL);   /* owner=消息窗，由其处理 WM_CTLCOLOREDIT */
    } else {
        g_hEdit = CreateWindowExW(
            0,
            L"EDIT", L"",
            WS_CHILD | WS_VISIBLE | ES_AUTOHSCROLL | ES_LEFT,
            PANEL_PAD, g_height - INPUT_H - PANEL_PAD, g_width - 2 * PANEL_PAD, INPUT_H,
            g_hPanel, NULL, g_hInst, NULL);
    }
    if (!g_hEdit) { OutputDebugStringW(L"PaladinsIME: create EDIT failed\n"); return; }

    /* 私聊下拉：默认隐藏 —— WS_EX_NOACTIVATE 让下拉点击不抢焦点不关 overlay */
    g_hCombo = CreateWindowExW(
        WS_EX_NOACTIVATE,
        L"COMBOBOX", L"",
        WS_CHILD | WS_HSCROLL | CBS_DROPDOWNLIST,
        PANEL_PAD, g_height - INPUT_H - PANEL_PAD, 140, 300,
        g_hPanel, (HMENU)(LONG_PTR)1001, g_hInst, NULL);
    if (!g_hCombo) { OutputDebugStringW(L"PaladinsIME: create ComboBox failed\n"); }
    else {
        ShowWindow(g_hCombo, SW_HIDE);
        /* 填充已有的最近好友（空的，打开时会自动填充） */
    }

    /* 字体：先试 "Microsoft YaHei UI"，失败回退 "Microsoft YaHei"，再失败回退系统默认 */
    {
        HFONT tryLog = NULL, tryTitle = NULL;
        const WCHAR *fontName = L"Microsoft YaHei UI";

        tryLog = CreateFontW(-13, 0, 0, 0, FW_NORMAL, 0, 0, 0,
            DEFAULT_CHARSET, OUT_DEFAULT_PRECIS, CLIP_DEFAULT_PRECIS,
            CLEARTYPE_QUALITY, DEFAULT_PITCH | FF_DONTCARE, fontName);
        tryTitle = CreateFontW(-11, 0, 0, 0, FW_BOLD, 0, 0, 0,
            DEFAULT_CHARSET, OUT_DEFAULT_PRECIS, CLIP_DEFAULT_PRECIS,
            CLEARTYPE_QUALITY, DEFAULT_PITCH | FF_DONTCARE, fontName);

        if (!tryLog || !tryTitle) {
            ChatLog(L"font '%ls' FAILED (log=%p title=%p), fallback to 'Microsoft YaHei'",
                    fontName, tryLog, tryTitle);
            if (tryLog) DeleteObject(tryLog);
            if (tryTitle) DeleteObject(tryTitle);
            fontName = L"Microsoft YaHei";
            tryLog = CreateFontW(-13, 0, 0, 0, FW_NORMAL, 0, 0, 0,
                DEFAULT_CHARSET, OUT_DEFAULT_PRECIS, CLIP_DEFAULT_PRECIS,
                CLEARTYPE_QUALITY, DEFAULT_PITCH | FF_DONTCARE, fontName);
            tryTitle = CreateFontW(-11, 0, 0, 0, FW_BOLD, 0, 0, 0,
                DEFAULT_CHARSET, OUT_DEFAULT_PRECIS, CLIP_DEFAULT_PRECIS,
                CLEARTYPE_QUALITY, DEFAULT_PITCH | FF_DONTCARE, fontName);
        }

        if (!tryLog || !tryTitle) {
            ChatLog(L"font fallback FAILED too (log=%p title=%p), using system default",
                    tryLog, tryTitle);
            g_fontLog = NULL;
            g_fontTitle = NULL;
        } else {
            ChatLog(L"font '%ls' OK (log=%p title=%p)", fontName, tryLog, tryTitle);
            g_fontLog = tryLog;
            g_fontTitle = tryTitle;
        }
    }

    SendMessageW(g_hEdit, WM_SETFONT, (WPARAM)g_fontLog, TRUE);
    SendMessageW(g_hEdit, EM_SETCUEBANNER, TRUE,
                 (LPARAM)L"回车发送 · Tab 翻译 · Esc 关闭");
    if (g_hCombo) SendMessageW(g_hCombo, WM_SETFONT, (WPARAM)g_fontLog, TRUE);

    g_EditOldProc = (WNDPROC)SetWindowLongPtrW(g_hEdit, GWLP_WNDPROC, (LONG_PTR)EditProc);

    ShowWindow(g_hPanel, SW_HIDE);
}

static DWORD WINAPI WorkerThread(LPVOID arg)
{
    (void)arg;
    g_ourTid = GetCurrentThreadId();
    SetProcessDpiAwarenessContext(DPI_AWARENESS_CONTEXT_PER_MONITOR_AWARE_V2);

    /* 初始化 Tab 缓冲区 */
    memset(g_tabs, 0, sizeof(g_tabs));
    memset(g_drafts, 0, sizeof(g_drafts));
    g_curTab = TAB_ALL;

    WNDCLASSEXW mw = {0};
    mw.cbSize = sizeof(mw);
    mw.lpfnWndProc = MsgWinProc;
    mw.hInstance = g_hInst;
    mw.lpszClassName = kMsgClass;
    RegisterClassExW(&mw);

    g_hMsgWin = CreateWindowExW(0, kMsgClass, L"", WS_POPUP,
        0, 0, 0, 0, HWND_MESSAGE, NULL, g_hInst, NULL);

    WNDCLASSEXW pw = {0};
    pw.cbSize        = sizeof(pw);
    pw.lpfnWndProc   = PanelProc;
    pw.hInstance     = g_hInst;
    pw.hCursor       = LoadCursor(NULL, IDC_ARROW);
    pw.hbrBackground = NULL;
    pw.lpszClassName = kPanelClass;
    RegisterClassExW(&pw);

    CreateProxyWindow();
    g_uiThreadId = GetCurrentThreadId();   /* 记录 UI 线程 ID（InvalidatePanel 线程安全用） */

    g_chatTrEvt = CreateEventW(NULL, FALSE, FALSE, NULL);
    if (g_chatTrEvt)
        g_chatTrThread = CreateThread(NULL, 0, ChatTranslateThread, NULL, 0, NULL);

    ChatInit(g_hInst, g_iniPath, g_hPanel);
    ChatLog(L"config=%ls", g_iniPath);
    ChatLog(L"bridge dir=%ls （快照/命令文件目录）", g_bridgeDir);
    ChatLog(L"hotkey mods=%u vk=%u", g_mods, g_vk);

    /* lua 模式：隐藏 panel 本体，但保留 EDIT（它会被移到 ImGui 输入框占位处）。
     * 热键仍由 C 注册——Ctrl+Enter 控制 EDIT 激活/静默。 */
    if (g_luaUi && g_hPanel) ShowWindow(g_hPanel, SW_HIDE);
    if (g_luaUi && g_hEdit) ShowWindow(g_hEdit, SW_HIDE);

    if (!RegisterHotKey(g_hMsgWin, HOTKEY_ID, g_mods, g_vk)) {
        DWORD err = GetLastError();
        ChatLog(L"input RegisterHotKey failed error=%lu", err);
        OutputDebugStringW(L"PaladinsIME: RegisterHotKey failed (key in use?)\n");
    } else {
        ChatLog(L"input RegisterHotKey OK (lua=%d)", g_luaUi);
    }

    /* F3：lua 模式下切换整个 ImGui 面板显示（默认开启静默态）；传统模式保留但无动作 */
    if (g_luaUi && !RegisterHotKey(g_hMsgWin, HOTKEY_F3, g_modsMain, g_vkMain)) {
        ChatLog(L"input RegisterHotKey F3 failed error=%lu", GetLastError());
    }

    {
        int useX = -1, useY = -1, useW = -1, useH = -1;

        /* 先读 ini 保存的位置 */
        WCHAR posStr[128] = {0};
        GetPrivateProfileStringW(L"window", L"pos", L"", posStr, 128, g_iniPath);
        if (posStr[0] && wcscmp(posStr, L"skip") != 0) {
            int x, y, w, h;
            if (swscanf(posStr, L"%d,%d,%d,%d", &x, &y, &w, &h) == 4 && w > 200 && h > 150) {
                useX = x; useY = y; useW = w; useH = h;
                ChatLog(L"init: restore saved pos %s", posStr);
            }
        }

        /* 没保存就默认贴游戏窗口右侧 */
        if (useX < 0) {
            HWND root = NULL;
            HWND fg = GetForegroundWindow();
            DWORD tid = GetWindowThreadProcessId(fg, NULL);
            GUITHREADINFO gti = {0}; gti.cbSize = sizeof(gti);
            if (GetGUIThreadInfo(tid, &gti)) {
                root = GetAncestor(gti.hwndFocus ? gti.hwndFocus : fg, GA_ROOT);
            }
            if (root && g_hPanel) {
                RECT gr;
                if (GetWindowRect(root, &gr)) {
                    useX = gr.right - g_width - 20;
                    useY = gr.top + 60;
                    if (useX < gr.left + 20) useX = gr.left + 20;
                }
            }
        }
        if (useW < 0) useW = g_width;
        if (useH < 0) useH = g_height;

        if (useX >= 0 && g_hPanel) {
            SetWindowPos(g_hPanel, NULL, useX, useY, useW, useH,
                         SWP_NOACTIVATE | SWP_NOZORDER);
        }
        /* 不 ShowWindow！默认隐藏，等用户 Ctrl+Enter 才显示 */
    }

    MSG m;
    /* 必须用非阻塞 PeekMessage：GetMessage 在无窗口消息时会阻塞，
     * 导致下面的 ProcessBridgeCommands 读不到 Lua 每帧写的 EDIT| 坐标，
     * 表现为 EDIT 位置刷新延后/不刷新、宽度不随窗口缩放。 */
    while (!g_stop) {
        if (PeekMessageW(&m, NULL, 0, 0, PM_REMOVE)) {
            if (m.message == WM_QUIT) break;
            TranslateMessage(&m);
            DispatchMessageW(&m);
        } else {
            Sleep(8);   /* 无消息时短暂让出 CPU，约 125Hz 轮询足够跟上 ImGui 帧 */
        }
        /* Lua 模式下全局检测 Tab 键：输入框有焦点时 C overlay 窗口收不到 WM_KEYDOWN，
         * 用 GetAsyncKeyState 边沿检测替代。排除 Alt+Tab（系统焦点切换）。 */
        if (g_luaUi && g_active && g_trEnabled && g_hEdit && IsWindow(g_hEdit)) {
            static BOOL wasTabDown = FALSE;
            BOOL tabDown = (GetAsyncKeyState(VK_TAB) & 0x8000) != 0;
            BOOL altTab = (GetKeyState(VK_MENU) & 0x8000) != 0;
            if (tabDown && !wasTabDown && !altTab) {
                OnTabKey();
            }
            wasTabDown = tabDown;
        }
        ProcessBridgeCommands();   /* Lua → C：EDIT| 坐标 / 切 Tab / 发送 */
        RecoverEditFocus();        /* Win+D/ALT+TAB 回游戏后恢复 EDIT 键盘焦点 */
        PublishSnapshot();         /* C → Lua：聊天记录（内部 150ms 节流） */
    }

    UnregisterHotKey(g_hMsgWin, HOTKEY_ID);
    UnregisterHotKey(g_hMsgWin, HOTKEY_F3);

    g_chatTrStop = TRUE;
    if (g_chatTrEvt) SetEvent(g_chatTrEvt);
    if (g_chatTrThread) {
        WaitForSingleObject(g_chatTrThread, 2000);
        CloseHandle(g_chatTrThread);
        g_chatTrThread = NULL;
    }
    if (g_chatTrEvt) { CloseHandle(g_chatTrEvt); g_chatTrEvt = NULL; }

    ChatShutdown();
    DetachFromGame();
    return 0;
}

/* ------------------------------------------------------------------ */
/* DLL 入口                                                            */
/* ------------------------------------------------------------------ */
BOOL WINAPI DllMain(HINSTANCE hinst, DWORD reason, LPVOID reserved)
{
    (void)reserved;
    if (reason == DLL_PROCESS_ATTACH) {
        DisableThreadLibraryCalls(hinst);
        g_hInst = hinst;
        InitializeCriticalSection(&g_trLock);
        InitializeCriticalSection(&g_msgLock);
        InitializeCriticalSection(&g_trListLock);   /* 翻译接口候选列表锁，LoadConfig 内部会用到 */
        LoadConfig();
        BridgeInit();   /* 桥接路径：只调 GetTempPathW，loader-lock 安全 */
        /* 绝不在 DllMain 里建窗口/抢焦点——只起线程，规避 loader lock 与卡死 */
        g_hThread = CreateThread(NULL, 0, WorkerThread, NULL, 0, NULL);
    } else if (reason == DLL_PROCESS_DETACH) {
        g_stop = TRUE;
        if (g_hMsgWin) PostMessageW(g_hMsgWin, WM_CLOSE, 0, 0);
        if (g_hThread) { WaitForSingleObject(g_hThread, 1000); CloseHandle(g_hThread); }
        /* 不 DeleteCriticalSection：游离的翻译线程可能仍在收尾，进程退出时随系统回收 */
    }
    return TRUE;
}




