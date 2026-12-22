/*
 * 聊天流捕获（P1：只观察，不翻译、不显示、不发送）
 *
 * 现状与目标
 *   审核建议不要用屏幕 OCR，改为直接从游戏聊天流取文本。本文件是该方案的地基：
 *   在游戏"聊天行构建函数"上挂一个只读观察点，把每条聊天行的
 *   频道 / 发送者 / 目标 / 正文 原样记录下来，用于实机确认：
 *     - 函数能否被定位（硬 RVA 命中，或全模块序言扫描命中）；
 *     - 比赛内与大厅里真实的频道 id；
 *     - FString 布局是否仍是 +0x00 正文 / +0x10 发送者 / +0x20 目标。
 *
 * 安全边界（可写进 mod 说明）
 *   1. 只挂一处，且永远转调原函数，绝不吞掉或改写游戏消息；
 *   2. 被挂钩字节必须逐字节匹配已知序言，不匹配直接放弃（不影响任何功能）；
 *   3. 覆盖的 5 字节恰好是 3 条完整指令且不含 RIP 相对寻址，
 *      可原样重放到 trampoline，不破坏指令边界；
 *   4. 游戏线程回调里只做内存拷贝与格式化，写文件在独立线程；
 *   5. 卸载/退出时恢复原始字节，trampoline 内存不释放（防在途线程悬空）。
 */

#define WINVER        0x0A00
#define _WIN32_WINNT  0x0A00
#define UNICODE
#define _UNICODE

#include <windows.h>
#include <tlhelp32.h>
#include <stdio.h>
#include <stdlib.h>
#include <stdarg.h>
#include <wchar.h>
#include <string.h>
#include "chat.h"

/* 把 __DATE__/__TIME__ 这类窄字符串字面量转成宽字符 */
#define WSTR_(x) L##x
#define WSTR(x)  WSTR_(x)

/* ------------------------------------------------------------------ */
/* 常量                                                                */
/* ------------------------------------------------------------------ */

/* 8.1 build 的聊天行构建函数：cv 里为 FUN_1414b8150，RVA 0x14b8150。 */
#define LINE_BUILDER_RVA  0x14b8150ULL

#define PROLOGUE_LEN      12
#define PATCH_LEN         5

/* 前 3 条指令共 5 字节： mov rax,rsp(3) / push rsi(1) / push rdi(1)，
 * 不含相对分支与 RIP 相对寻址，可安全搬进 trampoline 原样重放。 */
static const BYTE kPrologue[PROLOGUE_LEN] = {
    0x48, 0x8B, 0xC4,             /* mov rax, rsp */
    0x56,                         /* push rsi */
    0x57,                         /* push rdi */
    0x41, 0x56,                   /* push r14 */
    0x48, 0x83, 0xEC, 0x60,       /* sub  rsp, 60h */
    0x48                          /* 下一条指令的 REX 前缀，仅用于签名匹配 */
};

/* 已知频道 id → 名字（来自 simple-chat 的实测表，P1 用日志核对） */
#define LOGQ_SLOTS      256
#define LOG_LINE        1200
#define LOG_BATCH       64
#define DUP_SLOTS       32
#define DUP_KEY         160

/* ------------------------------------------------------------------ */
/* 状态                                                                */
/* ------------------------------------------------------------------ */

static HINSTANCE  g_inst;
static HWND       g_notify;
static BOOL       g_debug      = TRUE;
static int        g_dumpLines  = 40;
static volatile LONG g_seq     = 0;

static BYTE      *g_target     = NULL;   /* 被挂钩的函数地址 */
static BYTE      *g_tramp      = NULL;   /* 原始指令重放区 + 跳回 */
static BOOL       g_hooked     = FALSE;
static WCHAR      g_whereMod[MAX_PATH] = L"?";

static CRITICAL_SECTION g_logLock;
static WCHAR    (*g_logq)[LOG_LINE] = NULL;      /* VirtualAlloc，不释放 */
static WCHAR    (*g_scratch)[LOG_LINE] = NULL;
static int        g_logHead = 0, g_logCount = 0, g_logDropped = 0;
static HANDLE     g_logEvt = NULL, g_logThread = NULL, g_logFile = INVALID_HANDLE_VALUE;
static BOOL       g_logReady = FALSE, g_logStop = FALSE;

typedef struct {
    DWORD tick;
    WCHAR key[DUP_KEY];
} DupSlot;
static DupSlot   *g_dup = NULL;
static volatile LONG g_dupSeq = 0;

/* 3 个参数全在 x64 fastcall 寄存器里，正好对上游戏函数的入参 */
typedef long long (*LineBuilderFn)(void *mgr, void *line, void *extra);
static LineBuilderFn g_original = NULL;

/* ------------------------------------------------------------------ */
/* 聊天行环形缓冲（界面增量读取）                                      */
/* ------------------------------------------------------------------ */

#define RING_SLOTS 256

static ChatLine        *g_ring       = NULL;   /* VirtualAlloc，不释放 */
static CRITICAL_SECTION g_ringLock;
static volatile LONG    g_ringSeq    = 0;
static BOOL             g_ringReady  = FALSE;

static int g_chanTeam    = 3;
static int g_chanParty   = 4;
static int g_chanWhisper = 6;

static WCHAR g_ownName[64];                    /* 从私聊行/自己的回声里学到的本机名 */

/* ProcessSendJob —— 游戏线程执行 SendJob；前置声明（ChatLineThunk 里要用） */
static void ProcessSendJob(void);

/* ChatLineThunk 被调次数计数器（诊断） */
static volatile LONG g_thunkCallCount = 0;

/* 自己刚发出的消息：等游戏把回声再走一遍聊天行时用来去重 */
#define PENDING_SLOTS 8
typedef struct {
    DWORD tick;
    int   ch;
    WCHAR text[512];
} PendingSend;
static PendingSend *g_pending = NULL;
static volatile LONG g_pendingSeq = 0;

/* ------------------------------------------------------------------ */
/* 游戏聊天发送函数                                                    */
/* ------------------------------------------------------------------ */

/* FUN_1414ce740(chatManager, message, recipient, channel) */
typedef long long (*SendFn)(void *mgr, void *msg, void *rec, unsigned channel);
/* FUN_1414bd1e0()：取 chatManager（无参，纯读取） */
typedef void *(*MgrFn)(void);

static SendFn g_sendFn = NULL;
static MgrFn  g_mgrFn  = NULL;

/* ------------------------------------------------------------------ */
/* 通用内存工具                                                        */
/* ------------------------------------------------------------------ */

/* 判断 [p, p+n) 是否整段落在已提交且可读的内存里。
 * 这是"读游戏结构体前的最低保险"：坏指针不会把游戏带走。 */
static BOOL SafeRange(const void *p, size_t n)
{
    uintptr_t a = (uintptr_t)p;
    uintptr_t end;

    if (!a || !n) return FALSE;
    if (a + n < a) return FALSE;         /* 溢出 */
    end = a + n;

    while (a < end) {
        MEMORY_BASIC_INFORMATION mbi;
        uintptr_t regionEnd;

        if (!VirtualQuery((LPCVOID)a, &mbi, sizeof(mbi))) return FALSE;
        if (mbi.State != MEM_COMMIT) return FALSE;
        if (mbi.Protect & (PAGE_NOACCESS | PAGE_GUARD)) return FALSE;

        regionEnd = (uintptr_t)mbi.BaseAddress + mbi.RegionSize;
        if (regionEnd <= a) return FALSE;
        a = regionEnd;
    }
    return TRUE;
}

/* UE3 的 FString 就是 TArray<WCHAR>：{ WCHAR *Data; int Num; int Max; } */
typedef struct {
    WCHAR *data;
    int    num;
    int    max;
} UString;

/* 读一个 FString 到 dst（宽字符）。返回原始字符数，负值表示异常。 */
static int ReadUString(void *at, WCHAR *dst, int cap)
{
    UString s;

    if (!at || cap < 2 || !SafeRange(at, sizeof(s))) return -1;
    memcpy(&s, at, sizeof(s));
    dst[0] = 0;

    if (!s.data) return 0;
    if (s.num <= 0) return s.num;
    if (s.num > 8192) return -2;

    if (s.num > cap - 1) {
        if (!SafeRange(s.data, (size_t)(cap - 1) * sizeof(WCHAR))) return -3;
        memcpy(dst, s.data, (size_t)(cap - 1) * sizeof(WCHAR));
        dst[cap - 1] = 0;
        return s.num;
    }
    if (!SafeRange(s.data, (size_t)s.num * sizeof(WCHAR))) return -3;
    memcpy(dst, s.data, (size_t)s.num * sizeof(WCHAR));
    dst[s.num] = 0;

    /* UE 的 Num 通常含结尾 NUL，去掉避免日志里多空行 */
    while (s.num > 0 && dst[s.num - 1] == 0) dst[--s.num] = 0;
    return s.num;
}

static void HexDump(WCHAR *out, int cap, const BYTE *p, int len)
{
    int i, o = 0;

    out[0] = 0;
    for (i = 0; i < len; i += 16) {
        int j;
        o += _snwprintf(out + o, (size_t)(cap - o), L"  %p:", (const void *)(p + i));
        for (j = 0; j < 16 && i + j < len; ++j)
            o += _snwprintf(out + o, (size_t)(cap - o), L" %02X", p[i + j]);
        o += _snwprintf(out + o, (size_t)(cap - o), L"\n");
        if (o > cap - 96) break;
    }
    out[cap - 1] = 0;
}

/* ------------------------------------------------------------------ */
/* 异步日志：游戏线程只入队，写盘在独立线程                            */
/* ------------------------------------------------------------------ */

static void LogWriteLine(const WCHAR *s)
{
    /* LOG_LINE 个 WCHAR 最坏全是 CJK（UTF-8 3 字节/字符），*2 会不够导致转换失败 */
    char utf8[LOG_LINE * 4];
    int bytes;

    if (g_logFile == INVALID_HANDLE_VALUE) return;
    bytes = WideCharToMultiByte(CP_UTF8, 0, s, -1, utf8, (int)sizeof(utf8) - 2, NULL, NULL);
    if (bytes <= 0) {
        /* 转换失败也不能静默吞掉，否则日志里只剩时间戳 */
        static const char fail[] = "<<log line dropped: UTF-8 conversion failed>>\n";
        WriteFile(g_logFile, fail, (DWORD)(sizeof(fail) - 1), NULL, NULL);
        return;
    }
    if (bytes <= 1) return;

    utf8[bytes - 1] = '\n';
    WriteFile(g_logFile, utf8, (DWORD)bytes, NULL, NULL);
}

static void LogFlush(void)
{
    for (;;) {
        int n = 0, i, dropped = 0, take;

        EnterCriticalSection(&g_logLock);
        /* 必须先算出实际条数再取：之前的 while (n < LOG_BATCH && g_logCount > 0)
         * 循环内不减计数，队列里只要有一条就会取满 64 条，把 g_logCount 减成负数，
         * 之后所有日志全部卡在队列里写不出来 */
        take = (g_logCount < LOG_BATCH) ? g_logCount : LOG_BATCH;
        for (n = 0; n < take; ++n) {
            int slot = (g_logHead + n) % LOGQ_SLOTS;
            memcpy(g_scratch[n], g_logq[slot], sizeof(g_logq[0]));
        }
        g_logHead = (g_logHead + n) % LOGQ_SLOTS;
        g_logCount -= n;
        if (g_logDropped) { dropped = g_logDropped; g_logDropped = 0; }
        LeaveCriticalSection(&g_logLock);

        for (i = 0; i < n; ++i) {
            WCHAR ts[64];
            SYSTEMTIME st;
            GetLocalTime(&st);
            _snwprintf(ts, 64,
                L"[%04u-%02u-%02u %02u:%02u:%02u.%03u] ",
                st.wYear, st.wMonth, st.wDay,
                st.wHour, st.wMinute, st.wSecond, st.wMilliseconds);
            LogWriteLine(ts);
            LogWriteLine(g_scratch[i]);
        }
        if (dropped) {
            WCHAR ts[96];
            SYSTEMTIME st;
            GetLocalTime(&st);
            _snwprintf(ts, 96,
                L"[%04u-%02u-%02u %02u:%02u:%02u.%03u] (log queue dropped %d lines)",
                st.wYear, st.wMonth, st.wDay,
                st.wHour, st.wMinute, st.wSecond, st.wMilliseconds, dropped);
            LogWriteLine(ts);
        }
        if (g_logFile != INVALID_HANDLE_VALUE) FlushFileBuffers(g_logFile);
        if (n < LOG_BATCH) break;
    }
}

static DWORD WINAPI LogThread(LPVOID arg)
{
    (void)arg;
    while (!g_logStop) {
        WaitForSingleObject(g_logEvt, 200);
        LogFlush();
    }
    LogFlush();
    return 0;
}

void ChatLog(const WCHAR *fmt, ...)
{
    WCHAR line[LOG_LINE];
    va_list ap;

    if (!g_logReady) return;

    va_start(ap, fmt);
    _vsnwprintf(line, LOG_LINE, fmt, ap);
    va_end(ap);
    line[LOG_LINE - 1] = 0;

    EnterCriticalSection(&g_logLock);
    if (g_logCount >= LOGQ_SLOTS) {
        ++g_logDropped;
    } else {
        int slot = (g_logHead + g_logCount) % LOGQ_SLOTS;
        memcpy(g_logq[slot], line, sizeof(line));
        ++g_logCount;
    }
    LeaveCriticalSection(&g_logLock);
    if (g_logEvt) SetEvent(g_logEvt);
}

static BOOL LogOpen(const WCHAR *iniPath)
{
    WCHAR path[MAX_PATH + 32];

    /* 队列与暂存区用 VirtualAlloc：卸载后可能有在途线程，永不释放更安全 */
    g_logq = (WCHAR (*)[LOG_LINE])VirtualAlloc(NULL, (SIZE_T)LOGQ_SLOTS * sizeof(g_logq[0]),
                                               MEM_COMMIT | MEM_RESERVE, PAGE_READWRITE);
    g_scratch = (WCHAR (*)[LOG_LINE])VirtualAlloc(NULL, (SIZE_T)LOG_BATCH * sizeof(g_scratch[0]),
                                                  MEM_COMMIT | MEM_RESERVE, PAGE_READWRITE);
    g_dup = (DupSlot *)VirtualAlloc(NULL, sizeof(DupSlot) * DUP_SLOTS,
                                    MEM_COMMIT | MEM_RESERVE, PAGE_READWRITE);
    if (!g_logq || !g_scratch || !g_dup) return FALSE;

    InitializeCriticalSection(&g_logLock);

    /* 优先写 ini 同目录；不可写则退回 %TEMP% */
    path[0] = 0;
    if (iniPath && iniPath[0]) {
        const WCHAR *s = wcsrchr(iniPath, L'\\');
        if (s) {
            int n = (int)(s - iniPath);
            if (n > 0 && n < MAX_PATH) {
                memcpy(path, iniPath, (size_t)n * sizeof(WCHAR));
                path[n] = 0;
                wcscat(path, L"\\chat-debug.log");
            }
        }
    }
    g_logFile = INVALID_HANDLE_VALUE;
    if (path[0])
        g_logFile = CreateFileW(path, GENERIC_WRITE, FILE_SHARE_READ | FILE_SHARE_WRITE,
                                NULL, CREATE_ALWAYS, FILE_ATTRIBUTE_NORMAL, NULL);
    if (g_logFile == INVALID_HANDLE_VALUE) {
        WCHAR temp[MAX_PATH];
        if (GetTempPathW(MAX_PATH, temp)) {
            _snwprintf(path, MAX_PATH + 32, L"%lsPaladinsIME_chat.log", temp);
            path[MAX_PATH - 1] = 0;
            g_logFile = CreateFileW(path, GENERIC_WRITE, FILE_SHARE_READ | FILE_SHARE_WRITE,
                                    NULL, CREATE_ALWAYS, FILE_ATTRIBUTE_NORMAL, NULL);
        }
    }
    if (g_logFile == INVALID_HANDLE_VALUE) return FALSE;

    /* 每次启动清空重建：写 UTF-8 BOM（文件必然刚被 truncate，size=0） */
    {
        static const char bom[] = "\xEF\xBB\xBF";
        DWORD old;
        SetFilePointer(g_logFile, 0, NULL, FILE_BEGIN);
        WriteFile(g_logFile, bom, 3, &old, NULL);
    }

    g_logEvt = CreateEventW(NULL, FALSE, FALSE, NULL);
    g_logReady = TRUE;
    g_logStop = FALSE;
    g_logThread = CreateThread(NULL, 0, LogThread, NULL, 0, NULL);

    ChatLog(L"log file: %ls", path);
    return TRUE;
}

/* ------------------------------------------------------------------ */
/* 线程暂停：改写可执行字节时必须的礼仪                                */
/* ------------------------------------------------------------------ */

static int SuspendOthers(HANDLE *hs, int cap)
{
    DWORD self = GetCurrentThreadId();
    DWORD pid  = GetCurrentProcessId();
    HANDLE snap;
    THREADENTRY32 te;
    int n = 0;

    snap = CreateToolhelp32Snapshot(TH32CS_SNAPTHREAD, 0);
    if (snap == INVALID_HANDLE_VALUE) return 0;

    te.dwSize = sizeof(te);
    if (Thread32First(snap, &te)) {
        do {
            HANDLE h;
            if (te.th32OwnerProcessID != pid || te.th32ThreadID == self) continue;
            if (n >= cap) break;
            h = OpenThread(THREAD_SUSPEND_RESUME, FALSE, te.th32ThreadID);
            if (!h) continue;
            if (SuspendThread(h) == (DWORD)-1) { CloseHandle(h); continue; }
            hs[n++] = h;
        } while (Thread32Next(snap, &te));
    }
    CloseHandle(snap);
    return n;
}

static void ResumeOthers(HANDLE *hs, int n)
{
    while (n-- > 0) { ResumeThread(hs[n]); CloseHandle(hs[n]); }
}

static BOOL PatchBytes(void *at, const void *src, size_t len)
{
    DWORD old = 0, tmp = 0;

    if (!VirtualProtect(at, len, PAGE_EXECUTE_READWRITE, &old)) return FALSE;
    memcpy(at, src, len);
    FlushInstructionCache(GetCurrentProcess(), at, len);
    VirtualProtect(at, len, old, &tmp);
    return TRUE;
}

/* ------------------------------------------------------------------ */
/* 函数定位                                                            */
/* ------------------------------------------------------------------ */

static BYTE *ScanRange(BYTE *base, size_t size)
{
    BYTE *p, *end;

    if (!base || size < PROLOGUE_LEN) return NULL;
    end = base + size - PROLOGUE_LEN;
    for (p = base; p <= end; ++p)
        if (memcmp(p, kPrologue, PROLOGUE_LEN) == 0) return p;
    return NULL;
}

/* 扫一个模块的可执行节，返回首个命中 */
static BYTE *ScanModule(HMODULE mod, int *sectionsHit)
{
    BYTE *b = (BYTE *)mod;
    IMAGE_DOS_HEADER *dos;
    IMAGE_NT_HEADERS64 *nt;
    IMAGE_SECTION_HEADER *sec;
    int i;

    *sectionsHit = 0;
    if (!b || !SafeRange(b, sizeof(IMAGE_DOS_HEADER))) return NULL;
    dos = (IMAGE_DOS_HEADER *)b;
    if (dos->e_magic != IMAGE_DOS_SIGNATURE) return NULL;
    if (!SafeRange(b + dos->e_lfanew, sizeof(IMAGE_NT_HEADERS64))) return NULL;
    nt = (IMAGE_NT_HEADERS64 *)(b + dos->e_lfanew);
    if (nt->Signature != IMAGE_NT_SIGNATURE) return NULL;

    sec = IMAGE_FIRST_SECTION(nt);
    for (i = 0; i < (int)nt->FileHeader.NumberOfSections; ++i) {
        BYTE *start;
        DWORD size;
        BYTE *hit;
        if (!(sec[i].Characteristics & IMAGE_SCN_MEM_EXECUTE)) continue;
        start = b + sec[i].VirtualAddress;
        size = sec[i].Misc.VirtualSize ? sec[i].Misc.VirtualSize : sec[i].SizeOfRawData;
        if (!SafeRange(start, size)) continue;
        hit = ScanRange(start, size);
        if (hit) { ++*sectionsHit; if (*sectionsHit == 1) return hit; }
    }
    return NULL;
}

static BYTE *FindLineBuilder(void)
{
    HMODULE exeMod = GetModuleHandleW(NULL);
    BYTE *byRva = NULL;
    int secHit = 0;

    /* 1) 硬 RVA（快，且能直接对上 cv 里的 FUN_1414b8150） */
    if (exeMod) {
        byRva = (BYTE *)exeMod + LINE_BUILDER_RVA;
        if (SafeRange(byRva, PROLOGUE_LEN) &&
            memcmp(byRva, kPrologue, PROLOGUE_LEN) == 0) {
            wcscpy(g_whereMod, L"exe@rva");
            ChatLog(L"locate: prologue matched at exe+RVA 0x%llX (%p)",
                    (unsigned long long)LINE_BUILDER_RVA, byRva);
            return byRva;
        }
        ChatLog(L"locate: exe+RVA 0x%llX prologue mismatch (game updated?)",
                (unsigned long long)LINE_BUILDER_RVA);
    }

    /* 2) 全模块扫描可执行节：RVA 变了也还能找到 */
    {
        HANDLE snap;
        MODULEENTRY32W me;
        HMODULE self = NULL;

        GetModuleHandleExW(GET_MODULE_HANDLE_EX_FLAG_FROM_ADDRESS |
                           GET_MODULE_HANDLE_EX_FLAG_UNCHANGED_REFCOUNT,
                           (LPCWSTR)(void *)&FindLineBuilder, &self);

        snap = CreateToolhelp32Snapshot(TH32CS_SNAPMODULE, GetCurrentProcessId());
        if (snap != INVALID_HANDLE_VALUE) {
            me.dwSize = sizeof(me);
            if (Module32FirstW(snap, &me)) {
                do {
                    BYTE *hit;
                    if ((HMODULE)me.modBaseAddr == self) continue;   /* 跳过自己 */
                    secHit = 0;
                    hit = ScanModule((HMODULE)me.modBaseAddr, &secHit);
                    if (hit) {
                        _snwprintf(g_whereMod, MAX_PATH, L"%ls@scan", me.szModule);
                        g_whereMod[MAX_PATH - 1] = 0;
                        ChatLog(L"locate: prologue found in %ls at %p",
                                me.szModule, hit);
                        CloseHandle(snap);
                        return hit;
                    }
                } while (Module32NextW(snap, &me));
            }
            CloseHandle(snap);
        }
    }

    return NULL;
}

/* ------------------------------------------------------------------ */
/* 安装 / 卸载                                                         */
/* ------------------------------------------------------------------ */

static void *AllocNear(void *target)
{
    SYSTEM_INFO si;
    uintptr_t gran, base;
    uintptr_t d;
    const uintptr_t limit = 0x20000000ULL;   /* 512MB，远小于 rel32 的 2GB */

    GetSystemInfo(&si);
    gran = si.dwAllocationGranularity ? si.dwAllocationGranularity : 0x10000;
    base = (uintptr_t)target & ~(uintptr_t)(gran - 1);

    for (d = gran; d < limit; d += gran) {
        void *p = VirtualAlloc((void *)(base + d), 0x1000,
                               MEM_COMMIT | MEM_RESERVE, PAGE_EXECUTE_READWRITE);
        if (p) return p;
        if (base > d) {
            p = VirtualAlloc((void *)(base - d), 0x1000,
                             MEM_COMMIT | MEM_RESERVE, PAGE_EXECUTE_READWRITE);
            if (p) return p;
        }
    }
    return NULL;
}

static long long ChatLineThunk(void *mgr, void *line, void *extra);

static BOOL InstallHook(BYTE *addr)
{
    BYTE *tramp;
    size_t off;

    g_original = NULL;
    g_tramp = NULL;

    if (!SafeRange(addr, PROLOGUE_LEN)) {
        ChatLog(L"hook: target not readable");
        return FALSE;
    }
    /* 已被别的 mod 改过（常见 E9/FF25 跳板）→ 宁可放弃也不硬来 */
    if (addr[0] == 0xE9 || addr[0] == 0xEB || (addr[0] == 0xFF && addr[1] == 0x25)) {
        ChatLog(L"hook: target already patched by someone else, skip");
        return FALSE;
    }
    if (memcmp(addr, kPrologue, PROLOGUE_LEN) != 0) {
        ChatLog(L"hook: prologue mismatch, skip");
        return FALSE;
    }

    tramp = (BYTE *)AllocNear(addr);
    if (!tramp) {
        ChatLog(L"hook: no executable page within +-512MB, abort");
        return FALSE;
    }

    /* trampoline 布局：
     *   [+0 .. +4]  原 5 字节（= g_original，供 thunk 转调）
     *   [+5]        E9 rel32 → addr+5（原函数的继续部分）
     *   [+16]       mov rax, ChatLineThunk / jmp rax（调用存根） */
    memcpy(tramp, addr, PATCH_LEN);
    tramp[PATCH_LEN] = 0xE9;
    *(INT32 *)(tramp + PATCH_LEN + 1) =
        (INT32)((addr + PATCH_LEN) - (tramp + PATCH_LEN + 5));

    off = 16;
    tramp[off + 0] = 0x48;   /* mov rax, imm64 */
    tramp[off + 1] = 0xB8;
    *(unsigned long long *)(tramp + off + 2) = (unsigned long long)(uintptr_t)ChatLineThunk;
    tramp[off + 10] = 0xFF;  /* jmp rax */
    tramp[off + 11] = 0xE0;
    FlushInstructionCache(GetCurrentProcess(), tramp, 32);

    g_tramp = tramp;
    g_original = (LineBuilderFn)(void *)tramp;   /* tramp+0 即原始逻辑 */
    g_target = addr;

    /* 主入口只覆盖 5 字节：E9 → tramp+16 的调用存根。
     * ChatLineThunk 在 DLL 里，可能距游戏模块超过 rel32 的 2GB，
     * 所以只能先跳到就近的存根，再由存根用绝对跳转过去。 */
    {
        BYTE patch[PATCH_LEN];
        HANDLE hs[256];
        int n;

        patch[0] = 0xE9;
        *(INT32 *)(patch + 1) = (INT32)((tramp + 16) - (addr + PATCH_LEN));

        n = SuspendOthers(hs, 256);
        if (!PatchBytes(addr, patch, PATCH_LEN)) {
            ResumeOthers(hs, n);
            ChatLog(L"hook: VirtualProtect failed error=%lu", GetLastError());
            g_original = NULL;
            return FALSE;
        }
        ResumeOthers(hs, n);
        ChatLog(L"hook: installed at %p -> tramp %p (%d threads paused)", addr, tramp, n);
    }

    g_hooked = TRUE;
    return TRUE;
}

static void RemoveHook(void)
{
    HANDLE hs[256];
    int n;

    if (!g_hooked || !g_target) return;
    n = SuspendOthers(hs, 256);
    PatchBytes(g_target, kPrologue, PATCH_LEN);
    ResumeOthers(hs, n);
    g_hooked = FALSE;
    /* trampoline 与 thunk 所在页不释放：极端情况下仍有线程在里面执行 */
    ChatLog(L"hook: removed");
}

/* ------------------------------------------------------------------ */
/* 捕获                                                                */
/* ------------------------------------------------------------------ */

static const WCHAR *ChannelName(int ch)
{
    /* 频道表来自 simple-chat 实测；2026-12 实机（靶场，8.1 build）已确认：
     *   3 = TEAM（玩家发言，sender 有值）、9 = SYSTEM（入队/好友上下线通知）。
     *   0/1/2=GLOBAL、4/5=PARTY、6=WHISPER 尚未在实机日志里见到。 */
    switch (ch) {
    case 0: case 1: case 2: return L"GLOBAL";
    case 3:            return L"TEAM";
    case 4: case 5:    return L"PARTY";
    case 6:            return L"WHISPER";
    case 7: case 8: case 9: return L"SYSTEM";
    default:           return L"OTHER";
    }
}

static BOOL IsDuplicate(const WCHAR *key)
{
    DWORD now = GetTickCount();
    int i, slot;

    if (!g_dup) return FALSE;
    for (i = 0; i < DUP_SLOTS; ++i) {
        DupSlot *d = &g_dup[i];
        if (d->tick && (DWORD)(now - d->tick) < 2500 && d->key[0] &&
            wcscmp(d->key, key) == 0)
            return TRUE;
    }
    slot = (int)(InterlockedIncrement(&g_dupSeq) & (DUP_SLOTS - 1));
    g_dup[slot].tick = now;
    wcsncpy(g_dup[slot].key, key, DUP_KEY - 1);
    g_dup[slot].key[DUP_KEY - 1] = 0;
    return FALSE;
}

/* ------------------------------------------------------------------ */
/* 环形缓冲：给界面增量读取                                            */
/* ------------------------------------------------------------------ */

static ChatLine *RingSlot(LONG seq)
{
    return &g_ring[(DWORD)seq % RING_SLOTS];
}

static void PostChatLine(void)
{
    if (g_notify && IsWindow(g_notify))
        PostMessageW(g_notify, WM_APP_CHATLINE, 0, 0);
}

static void AppendCaptured(int ch, const WCHAR *sender, const WCHAR *target,
                           const WCHAR *text, BOOL out)
{
    ChatLine *e;
    LONG seq;

    if (!g_ringReady || !g_ring || !text || !text[0]) return;

    EnterCriticalSection(&g_ringLock);
    seq = ++g_ringSeq;
    e = RingSlot(seq);
    e->seq = (DWORD)seq;
    e->tick = GetTickCount();
    e->channel = ch;
    e->out = out ? 1 : 0;
    wcsncpy(e->sender, sender ? sender : L"", 63); e->sender[63] = 0;
    wcsncpy(e->target, target ? target : L"", 63); e->target[63] = 0;
    wcsncpy(e->text, text, 511); e->text[511] = 0;
    LeaveCriticalSection(&g_ringLock);

    PostChatLine();
}

int ChatReadSince(DWORD afterSeq, ChatLine *out, int cap, DWORD *lastSeq)
{
    int n = 0;
    DWORD last = afterSeq;
    LONG newest;

    if (lastSeq) *lastSeq = afterSeq;
    if (!g_ringReady || !g_ring || !out || cap <= 0) return 0;

    EnterCriticalSection(&g_ringLock);
    newest = g_ringSeq;
    for (LONG s = (LONG)afterSeq + 1; s <= newest && n < cap; ++s) {
        ChatLine *e = RingSlot(s);
        if (e->seq == (DWORD)s) out[n++] = *e;
        last = (DWORD)s;
    }
    LeaveCriticalSection(&g_ringLock);

    if (lastSeq) *lastSeq = last;
    return n;
}

/* ------------------------------------------------------------------ */
/* 发送去重：自己刚发出的那条，等游戏把回声再送来时跳过                */
/* ------------------------------------------------------------------ */

static void AddPending(int ch, const WCHAR *text)
{
    int slot;

    if (!g_pending) return;
    slot = (int)(InterlockedIncrement(&g_pendingSeq) & (PENDING_SLOTS - 1));
    EnterCriticalSection(&g_ringLock);
    g_pending[slot].tick = GetTickCount();
    g_pending[slot].ch = ch;
    wcsncpy(g_pending[slot].text, text, 511);
    g_pending[slot].text[511] = 0;
    LeaveCriticalSection(&g_ringLock);
}

static void LearnOwnName(const WCHAR *name)
{
    if (!name || !name[0] || !g_ringReady) return;
    EnterCriticalSection(&g_ringLock);
    if (!g_ownName[0]) {
        wcsncpy(g_ownName, name, 63);
        g_ownName[63] = 0;
    }
    LeaveCriticalSection(&g_ringLock);
    ChatLog(L"chat: learned own name \"%ls\"", name);
}

/* 游戏线程调用：只读内存 + 拷贝，绝对不碰文件、不碰窗口 */
static void ProbeLine(void *line)
{
    WCHAR msg[512], sender[128], target[128], key[DUP_KEY];
    DWORD dv[16];
    int ch = -1;
    long n;
    BOOL dup;

    if (!SafeRange((BYTE *)line + 0x40, sizeof(dv))) return;
    memcpy(dv, (BYTE *)line + 0x40, sizeof(dv));
    /* [+0x60] 是当前已知的频道字段；异常时也会把整段 dump 出来供核对 */
    { int v; memcpy(&v, (BYTE *)line + 0x60, sizeof(v)); ch = v; }

    ReadUString((BYTE *)line + 0x00, msg, 512);
    ReadUString((BYTE *)line + 0x10, sender, (int)(sizeof(sender) / sizeof(WCHAR)));
    ReadUString((BYTE *)line + 0x20, target, (int)(sizeof(target) / sizeof(WCHAR)));
    if (!msg[0]) return;

    _snwprintf(key, DUP_KEY, L"%d|%ls|%ls", ch, sender, msg);
    key[DUP_KEY - 1] = 0;

    dup = IsDuplicate(key);
    n = InterlockedIncrement(&g_seq);

    if (g_debug && g_logReady) {
        ChatLog(L"[%ld]%ls ch=%d(%ls) sender=\"%ls\" target=\"%ls\" text=\"%ls\"",
                n, dup ? L"(dup)" : L"",
                ch, ChannelName(ch), sender, target, msg);

        if (g_dumpLines > 0 && n <= g_dumpLines) {
            static const WCHAR *names[16] = {
                L"40", L"44", L"48", L"4C", L"50", L"54", L"58", L"5C",
                L"60", L"64", L"68", L"6C", L"70", L"74", L"78", L"7C"
            };
            WCHAR hex[1024], nums[512];
            int i, o = 0;
            for (i = 0; i < 16; ++i)
                o += _snwprintf(nums + o, sizeof(nums) / sizeof(WCHAR) - o,
                                L"%ls=%08lX%ls", names[i], (unsigned long)dv[i],
                                (i % 8 == 7) ? L"\n" : L" ");
            nums[sizeof(nums) / sizeof(WCHAR) - 1] = 0;
            HexDump(hex, 1024, (const BYTE *)line, 0x80);
            ChatLog(L"[%ld] line=%p\n%lsdwords:\n%ls", n, line, hex, nums);
        }
    }
    if (dup) return;

    /* sender 非空就学习自己名字 —— 无论这条是自己发的还是别人发的，
     * 游戏里 sender 字段总会包含本机玩家名（自己发的就填自己，
     * 别人发的就填别人，但我们只要第一条非空 sender 就能学到）*/
    if (sender[0] && !g_ownName[0]) LearnOwnName(sender);

    {
        BOOL out = FALSE;
        EnterCriticalSection(&g_ringLock);
        if (g_ownName[0] && sender[0] && wcscmp(sender, g_ownName) == 0)
            out = TRUE;
        LeaveCriticalSection(&g_ringLock);
        AppendCaptured(ch, sender, target, msg, out);
    }
}

/* 被游戏调用的入口：先观察，再原样转交 */
static long long ChatLineThunk(void *mgr, void *line, void *extra)
{
    InterlockedIncrement(&g_thunkCallCount);

    /* 游戏线程执行 SendJob（如果有的话）—— 这是跨线程 Send 的安全实现 */
    ProcessSendJob();

    if (line && g_ringReady) {
        ProbeLine(line);
    }
    if (!g_original) return 0;
    return g_original(mgr, line, extra);
}

/* ------------------------------------------------------------------ */
/* 特征码扫描（支持 ? 通配）与聊天发送                                  */
/* ------------------------------------------------------------------ */

typedef struct {
    BYTE bytes[128];
    BYTE mask[128];
    int  len;
    int  prefix;      /* 开头连续固定字节数，用于快速过滤 */
} Pattern;

static int HexVal(char c)
{
    if (c >= '0' && c <= '9') return c - '0';
    if (c >= 'a' && c <= 'f') return c - 'a' + 10;
    if (c >= 'A' && c <= 'F') return c - 'A' + 10;
    return -1;
}

static BOOL ParsePattern(const char *s, Pattern *p)
{
    int n = 0;

    p->len = 0;
    while (*s && n < (int)sizeof(p->bytes)) {
        while (*s == ' ' || *s == '\t' || *s == '\n' || *s == '\r') ++s;
        if (!*s) break;
        if (*s == '?') {
            p->mask[n] = 0;
            p->bytes[n] = 0;
            ++s;
            if (*s == '?') ++s;
        } else {
            int hi = HexVal(s[0]);
            int lo = HexVal(s[1]);
            if (hi < 0 || lo < 0) return FALSE;
            p->bytes[n] = (BYTE)((hi << 4) | lo);
            p->mask[n] = 1;
            s += 2;
        }
        ++n;
    }
    p->len = n;
    p->prefix = 0;
    while (p->prefix < n && p->mask[p->prefix]) ++p->prefix;
    return n > 0;
}

static BYTE *ScanPattern(const Pattern *p)
{
    HMODULE mod = GetModuleHandleW(NULL);
    BYTE *b = (BYTE *)mod;
    IMAGE_DOS_HEADER *dos;
    IMAGE_NT_HEADERS64 *nt;
    IMAGE_SECTION_HEADER *sec;
    int i;

    if (!b || !SafeRange(b, sizeof(IMAGE_DOS_HEADER))) return NULL;
    dos = (IMAGE_DOS_HEADER *)b;
    if (dos->e_magic != IMAGE_DOS_SIGNATURE) return NULL;
    if (!SafeRange(b + dos->e_lfanew, sizeof(IMAGE_NT_HEADERS64))) return NULL;
    nt = (IMAGE_NT_HEADERS64 *)(b + dos->e_lfanew);
    if (nt->Signature != IMAGE_NT_SIGNATURE) return NULL;

    sec = IMAGE_FIRST_SECTION(nt);
    for (i = 0; i < (int)nt->FileHeader.NumberOfSections; ++i) {
        BYTE *start, *end, *q;
        DWORD size;

        if (!(sec[i].Characteristics & IMAGE_SCN_MEM_EXECUTE)) continue;
        start = b + sec[i].VirtualAddress;
        size = sec[i].Misc.VirtualSize ? sec[i].Misc.VirtualSize : sec[i].SizeOfRawData;
        if (size < (DWORD)p->len || !SafeRange(start, size)) continue;
        end = start + size - p->len;

        q = start;
        while (q <= end) {
            int k, ok = 1;

            if (p->prefix > 0) {
                q = (BYTE *)memchr(q, p->bytes[0], (size_t)(end - q + 1));
                if (!q) break;
                if (memcmp(q, p->bytes, (size_t)p->prefix) != 0) { ++q; continue; }
            }
            for (k = 0; k < p->len; ++k) {
                if (p->mask[k] && q[k] != p->bytes[k]) { ok = 0; break; }
            }
            if (ok) return q;
            ++q;
        }
    }
    return NULL;
}

/* ------------------------------------------------------------------ */
/* 跨线程 Send：因为 UE3 SendFn 不是线程安全的，只能在游戏线程里调。   */
/* 方案：WorkerThread 填充 SendJob → 置 active=1；                    */
/*      ChatLineThunk（游戏线程）每次被调时扫 SendJob，               */
/*      active=1 就直接在游戏线程执行 SendFn，置 done 事件。           */
/* ------------------------------------------------------------------ */
typedef struct {
    volatile LONG  active;
    HANDLE         done;
    int            channel;
    WCHAR         *textAlloc;
    size_t         textLen;
    WCHAR          recBuf[64];
} SendJob;

static SendJob  g_sendJob  = {0};

/* 游戏线程里执行 SendJob —— ChatLineThunk 每次被调时扫一次 */
static void ProcessSendJob(void)
{
    LONG curActive = InterlockedCompareExchange(&g_sendJob.active, 0, 1);
    if (!curActive) return;    /* 正常情况：active=0，无 SendJob */
    SendJob *j = &g_sendJob;

    ChatLog(L"send: ProcessSendJob fired! ch=%d textLen=%zu text=\"%ls\" rec=\"%ls\"",
            j->channel, j->textLen, j->textAlloc ? j->textAlloc : L"?", j->recBuf);

    if (g_sendFn && g_mgrFn && j->textAlloc && j->textAlloc[0]) {
        UString msg, rec;
        void *mgr = g_mgrFn();
        if (mgr) {
            msg.data = j->textAlloc;
            msg.num  = (int)j->textLen;           /* 不含 null（UE FString num 定义） */
            msg.max  = (int)j->textLen + 1;       /* 含 null（缓冲区大小） */
            rec.data = j->recBuf;
            rec.num  = (int)wcslen(j->recBuf);    /* 不含 null */
            rec.max  = (int)rec.num + 1;          /* 含 null */
            long long ret = g_sendFn(mgr, &msg, &rec, (unsigned)j->channel);
            ChatLog(L"send: SendFn returned %lld (mgr=%p)", ret, mgr);
        } else {
            ChatLog(L"send: mgr is null in ProcessSendJob");
        }
    } else {
        ChatLog(L"send: guard fail sendFn=%p mgrFn=%p textAlloc=%p",
                (void*)g_sendFn, (void*)g_mgrFn, (void*)j->textAlloc);
    }

    if (j->textAlloc) { free(j->textAlloc); j->textAlloc = NULL; }
    HANDLE ev = (HANDLE)InterlockedExchangePointer((void* volatile*)&j->done, NULL);
    if (ev) { SetEvent(ev); CloseHandle(ev); }
}

/* WorkerThread 侧：填充 SendJob 并等待（最多 10 秒） */
static int QueueSendAndWait(int channel, const WCHAR *recipient,
                            const WCHAR *text, size_t len)
{
    /* 1. 准备 SendJob */
    g_sendJob.textAlloc = (WCHAR*)malloc((len + 1) * sizeof(WCHAR));
    if (!g_sendJob.textAlloc) return -1;
    memcpy(g_sendJob.textAlloc, text, len * sizeof(WCHAR));
    g_sendJob.textAlloc[len] = 0;
    g_sendJob.textLen = len;
    g_sendJob.channel = channel;
    g_sendJob.recBuf[0] = 0;
    if (recipient && recipient[0] && channel == g_chanWhisper) {
        wcsncpy(g_sendJob.recBuf, recipient, 63);
        g_sendJob.recBuf[63] = 0;
    }
    g_sendJob.done = CreateEventW(NULL, FALSE, FALSE, NULL);

    /* 2. 原子置 active=1 → 游戏线程看到就执行 */
    InterlockedExchange(&g_sendJob.active, 1);

    ChatLog(L"send: QUEUED ch=%d len=%zu text=\"%ls\" rec=\"%ls\" thunks-so-far=%ld active=1",
            channel, len, text,
            (recipient && recipient[0]) ? recipient : L"",
            g_thunkCallCount);

    /* 3. 等游戏线程处理（最多 3 秒）—— hook 静止时会快速 fallback 到 direct 路径 */
    DWORD wait = WaitForSingleObject(g_sendJob.done, 3000);

    ChatLog(L"send: WAIT RETURNED code=%u active-now=%ld done-handle-alive=%d thunks-during-wait=%ld",
            (unsigned)wait, (long)g_sendJob.active,
            (wait == WAIT_OBJECT_0) ? 1 : 0,
            g_thunkCallCount);

    /* 4. 如果超时，清掉 SendJob 让游戏线程别再碰 */
    if (wait != WAIT_OBJECT_0) {
        ChatLog(L"send: hook idle for 3s (no chat lines flowing), queued job dropped");
        InterlockedExchange(&g_sendJob.active, 0);
        if (g_sendJob.textAlloc) { free(g_sendJob.textAlloc); g_sendJob.textAlloc = NULL; }
        if (g_sendJob.done) { CloseHandle(g_sendJob.done); g_sendJob.done = NULL; }
        return -2;
    }

    /* 5. done 事件会被 ProcessSendJob 里 CloseHandle，这里不再碰 */
    return 0;
}

static void LocateSendFunctions(void)
{
    /* FUN_1414ce740：游戏聊天框按回车时的提交函数 */
    static const char *kSend =
        "48 8B C4 55 57 41 55 41 56 41 57 48 8B EC 48 81 EC 80 00 00 00 "
        "48 C7 45 C0 FE FF FF FF 48 89 58 08 48 89 70 10 41 8B F9";
    /* FUN_1414bd1e0：取 chatManager（无参） */
    static const char *kMgr =
        "48 8B 05 ? ? ? ? 48 85 C0 74 14 48 8B 80 40 03 00 00 48 85 C0 "
        "74 08 48 8B 80 A8 00 00 00 C3";
    Pattern p;
    BYTE *hit;

    if (!g_sendFn && ParsePattern(kSend, &p)) {
        hit = ScanPattern(&p);
        if (hit) {
            g_sendFn = (SendFn)(void *)hit;
            ChatLog(L"send: submit function at %p", hit);
        } else {
            ChatLog(L"send: submit signature NOT found (chat send disabled)");
        }
    }
    if (!g_mgrFn && ParsePattern(kMgr, &p)) {
        hit = ScanPattern(&p);
        if (hit) {
            g_mgrFn = (MgrFn)(void *)hit;
            ChatLog(L"send: chat manager getter at %p", hit);
        } else {
            ChatLog(L"send: chat manager getter NOT found");
        }
    }
}

BOOL ChatSendReady(void)
{
    return (g_sendFn && g_mgrFn) ? TRUE : FALSE;
}

int ChatChannelTeam(void)    { return g_chanTeam; }
int ChatChannelParty(void)   { return g_chanParty; }
int ChatChannelWhisper(void) { return g_chanWhisper; }

BOOL ChatSend(int channel, const WCHAR *recipient, const WCHAR *text)
{
    WCHAR rb[64];
    WCHAR own[64];
    size_t len;

    if (!g_sendFn || !g_mgrFn || !text || !text[0]) return FALSE;

    len = wcslen(text);
    if (len > 400) len = 400;

    rb[0] = 0;
    if (channel == g_chanWhisper && recipient && recipient[0]) {
        wcsncpy(rb, recipient, 63);
        rb[63] = 0;
    }

    /* 先入 pending（去重），参数传进去后由 SendOnGameThread 完整执行 */
    {
        WCHAR *mb = (WCHAR*)malloc((len + 1) * sizeof(WCHAR));
        if (!mb) return FALSE;
        memcpy(mb, text, len * sizeof(WCHAR));
        mb[len] = 0;
        AddPending(channel, mb);
        free(mb);
    }

    /* 双通道 Send：
     * 路径 A —— hook 驱动：QueueSendAndWait 等 ChatLineThunk 扫 SendJob（最安全，游戏线程执行）
     * 路径 B —— 直接跨线程：直接调 SendFn（兜底，hook 静止时用；UE3 大厅状态 SendFn 无锁竞争，安全）
     *
     * 先试路径 A 等 3 秒，hook 静止时（大厅没人说话、自己是唯一发消息的人）自动走 B。 */

    int dispatchOk = QueueSendAndWait(channel, recipient, text, len);

    if (dispatchOk == 0) {
        /* 路径 A 成功 —— hook 在 3 秒内扫了 SendJob，SendFn 已在游戏线程执行 */
        ChatLog(L"send: dispatched ch=%d to=\"%ls\" text=\"%ls\" [path=A hook-driven]", channel, rb, text);
    } else {
        /* 路径 A 超时 —— hook 静止（游戏里没 chat 活动），走路径 B 直接跨线程 */
        ChatLog(L"send: hook idle, fallback to direct cross-thread SendFn");
        {
            UString msg, rec;
            void *mgr = g_mgrFn();
            if (!mgr) {
                ChatLog(L"send: mgr is null in direct path");
                return FALSE;
            }
            msg.data = (WCHAR*)text;
            msg.num  = (int)len;              /* 不含 null */
            msg.max  = (int)len + 1;          /* 含 null */
            rec.data = rb;
            rec.num  = (int)wcslen(rb);       /* 不含 null */
            rec.max  = (int)rec.num + 1;      /* 含 null */

            long long ret = g_sendFn(mgr, &msg, &rec, (unsigned)channel);
            ChatLog(L"send: direct path SendFn ret=%lld mgr=%p", ret, mgr);
            ChatLog(L"send: dispatched ch=%d to=\"%ls\" text=\"%ls\" [path=B direct]", channel, rb, text);
        }
    }

    EnterCriticalSection(&g_ringLock);
    wcsncpy(own, g_ownName, 63); own[63] = 0;
    LeaveCriticalSection(&g_ringLock);

    AppendCaptured(channel, own, rb, text, TRUE);
    return TRUE;
}

/* ------------------------------------------------------------------ */
/* 对外接口                                                            */
/* ------------------------------------------------------------------ */

BOOL ChatInit(HINSTANCE inst, const WCHAR *iniPath, HWND notify)
{
    BOOL enabled;
    BYTE *addr;

    g_inst = inst;
    g_notify = notify;

    enabled    = GetPrivateProfileIntW(L"chat", L"enabled", 1, iniPath) != 0;
    g_debug    = GetPrivateProfileIntW(L"chat", L"debug", 1, iniPath) != 0;
    g_dumpLines = (int)GetPrivateProfileIntW(L"chat", L"dump_lines", 0, iniPath);
    if (g_dumpLines < 0) g_dumpLines = 0;

    g_chanTeam    = (int)GetPrivateProfileIntW(L"chat", L"chan_team", 3, iniPath);
    g_chanParty   = (int)GetPrivateProfileIntW(L"chat", L"chan_party", 4, iniPath);
    g_chanWhisper = (int)GetPrivateProfileIntW(L"chat", L"chan_whisper", 6, iniPath);
    if (g_chanTeam < 0 || g_chanTeam > 255) g_chanTeam = 3;
    if (g_chanParty < 0 || g_chanParty > 255) g_chanParty = 4;
    if (g_chanWhisper < 0 || g_chanWhisper > 255) g_chanWhisper = 6;

    /* 环形缓冲先就绪：即使日志文件打不开，聊天窗也能工作 */
    g_ring = (ChatLine *)VirtualAlloc(NULL, (SIZE_T)RING_SLOTS * sizeof(ChatLine),
                                      MEM_COMMIT | MEM_RESERVE, PAGE_READWRITE);
    g_pending = (PendingSend *)VirtualAlloc(NULL, sizeof(PendingSend) * PENDING_SLOTS,
                                            MEM_COMMIT | MEM_RESERVE, PAGE_READWRITE);
    if (!g_ring || !g_pending) return FALSE;
    InitializeCriticalSection(&g_ringLock);
    g_ringReady = TRUE;

    LogOpen(iniPath);   /* 失败也无妨，只是没有调试日志 */
    LocateSendFunctions();

    {
        WCHAR exe[MAX_PATH] = L"?";
        HMODULE exeMod = GetModuleHandleW(NULL);
        DWORD size = 0, ts = 0;

        GetModuleFileNameW(NULL, exe, MAX_PATH);
        if (exeMod) {
            IMAGE_DOS_HEADER *dos = (IMAGE_DOS_HEADER *)exeMod;
            if (SafeRange(dos, sizeof(*dos)) && dos->e_magic == IMAGE_DOS_SIGNATURE) {
                IMAGE_NT_HEADERS64 *nt = (IMAGE_NT_HEADERS64 *)((BYTE *)exeMod + dos->e_lfanew);
                if (SafeRange(nt, sizeof(*nt)) && nt->Signature == IMAGE_NT_SIGNATURE) {
                    size = nt->OptionalHeader.SizeOfImage;
                    ts   = nt->FileHeader.TimeDateStamp;
                }
            }
        }
        ChatLog(L"=== PaladinsIME chat (P2) build " WSTR(__DATE__) L" " WSTR(__TIME__) L" ===");
        ChatLog(L"exe=%ls base=%p size=0x%lX timestamp=0x%08lX",
                exe, (void *)exeMod, (unsigned long)size, (unsigned long)ts);
        ChatLog(L"config enabled=%d debug=%d dump_lines=%d chan=%d/%d/%d",
                enabled ? 1 : 0, g_debug ? 1 : 0, g_dumpLines,
                g_chanTeam, g_chanParty, g_chanWhisper);
        ChatLog(L"send ready=%d", ChatSendReady() ? 1 : 0);
    }

    if (!enabled) {
        ChatLog(L"[chat] enabled=0 -> no line hook installed (sending still works)");
        return TRUE;
    }

    addr = FindLineBuilder();
    if (!addr) {
        ChatLog(L"locate: FAILED - chat line builder not found (sending still works)");
        return TRUE;
    }

    if (!InstallHook(addr)) {
        ChatLog(L"hook: FAILED - capture disabled, game untouched (sending still works)");
        return TRUE;
    }

    ChatLog(L"hook: ready - chat lines flowing");
    return TRUE;
}

void ChatShutdown(void)
{
    RemoveHook();
    if (!g_logReady) return;
    ChatLog(L"=== chat stopped ===");

    g_logStop = TRUE;
    if (g_logEvt) SetEvent(g_logEvt);
    if (g_logThread) {
        WaitForSingleObject(g_logThread, 1500);
        CloseHandle(g_logThread);
        g_logThread = NULL;
    }
    if (g_logFile != INVALID_HANDLE_VALUE) {
        FlushFileBuffers(g_logFile);
        CloseHandle(g_logFile);
        g_logFile = INVALID_HANDLE_VALUE;
    }
    /* 不释放队列/临界区：之后可能仍有在途调用 */
    g_logReady = FALSE;
}