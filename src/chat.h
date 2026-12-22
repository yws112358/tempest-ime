#ifndef PALADINS_IME_CHAT_H
#define PALADINS_IME_CHAT_H

#include <windows.h>

/*
 * 聊天流：捕获游戏内每一条聊天行，并提供“按频道直发”的接口。
 *
 * 捕获：在游戏“聊天行构建函数”入口挂只读观察点，取出
 *      频道(+0x60) / 正文(+0x00) / 发送者(+0x10) / 目标(+0x20)，
 *      写入本模块的环形缓冲，然后立即执行原函数（消息照常显示）。
 *
 * 发送：调用游戏自己的聊天提交函数
 *      FUN_1414ce740(chatManager, message, recipient, channel)，
 *      频道 3=队伍、4=派对、6=私聊（按名字查人）。
 *
 * 该头文件只暴露“给界面用”的读取与发送接口，不含任何窗口代码。
 */

/* 聊天行到达时 PostMessage 给界面窗口（wParam/lParam 均为 0） */
#define WM_APP_CHATLINE (WM_APP + 10)
/* 某条收到的聊天行翻译完成，界面重绘即可 */
#define WM_APP_CHATTR   (WM_APP + 11)

typedef struct {
    DWORD seq;          /* 递增序号，界面用它做增量读取 */
    DWORD tick;         /* GetTickCount() */
    int   channel;      /* 游戏频道号：3=队伍 4/5=派对 6=私聊 7..9=系统 */
    int   out;          /* 1=自己发出的消息 */
    WCHAR sender[64];
    WCHAR target[64];
    WCHAR text[512];
} ChatLine;

BOOL ChatInit(HINSTANCE inst, const WCHAR *iniPath, HWND notify);
void ChatShutdown(void);
void ChatLog(const WCHAR *fmt, ...);

/* 读取 seq > afterSeq 的聊天行，最多 cap 条；lastSeq 返回已读到的最大序号 */
int  ChatReadSince(DWORD afterSeq, ChatLine *out, int cap, DWORD *lastSeq);

/* 向指定频道发送。channel=6 时 recipient 填玩家名；其他频道 recipient 可为空。
 * 返回 FALSE 表示游戏聊天接口未就绪（典型原因：特征扫描失败/还没有进入游戏）。 */
BOOL ChatSend(int channel, const WCHAR *recipient, const WCHAR *text);

/* 发送接口是否已定位（用于界面提示） */
BOOL ChatSendReady(void);

int  ChatChannelTeam(void);
int  ChatChannelParty(void);
int  ChatChannelWhisper(void);

#endif
