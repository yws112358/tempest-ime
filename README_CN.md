# PaladinsIME —— 游戏内嵌聊天窗 + 中文输入 + 自动翻译

> 语言：**简体中文** | [English](README.md)

为 Paladins 提供一个真正画在游戏帧里的 **ImGui 聊天浮窗**：直接从游戏自身聊天数据流读取原文（不截屏、不调 OCR、不启动子进程），自动把外语消息翻译成中文；输入框支持微软拼音/搜狗/QQ/小狼毫等系统中文输入法的候选框，回车发送时可自动把中文翻成英文，按频道直发队伍/派对/私聊。

## 架构

本项目是 **C 引擎 + Lua UI** 的混合结构，不是纯 Lua 也不是纯 C 窗口：

- **C DLL（`PaladinsIME.dll`）**：只读 hook 游戏聊天构建函数取消息、调用游戏自己的提交函数发送、翻译请求、管理一个原生 Win32 EDIT 输入框（用来承接输入法候选框）、与 Lua 通过临时目录的桥接文件交换数据。
- **Lua（`scripts/main.lua`）**：运行在 Tempest Scripting 运行时的 ImGui 层，画聊天流、5 个 Tab、好友下拉、清屏按钮，并把输入占位框坐标发给 C。
- **依赖**：必须安装 Tempest Scripting 组件（1.1.1 ~ 1.1.4 均可，1.1.4 已做兼容）。

> 为什么不用纯 Lua 输入框：Tempest Scripting 运行时没有把 IME 消息（`WM_IME_*` / `WM_CHAR`）桥接进 ImGui，候选框需要真实 Win32 窗口 + 插入点位置才能弹出。所以输入仍由原生 EDIT 承接，Lua 只负责绘制。

## 功能

- **内嵌聊天窗**：ImGui 半透明浮窗，5 个 Tab：系统 / 组队 / 队伍 / 私聊 / 综合；综合页汇总全部频道。
- **中文输入法支持**：原生 EDIT 控件承接 TSF/IMM 候选框，兼容主流中文输入法。
- **自动翻译（收）**：外语消息自动翻成中文，原文可折叠查看。
- **自动翻译（发）**：输入后回车，中文自动翻成英文再发送（可关）。
- **在线好友**：私聊页下拉可选最近私聊对象 + 在线好友。
- **命令式发送**：`/w 名字 消息`、`/r 名字 消息`（或选好友后直接输入）、`/p`、`/t`。
- **清屏**：面板顶部「清屏」按钮，清空当前累积的聊天流。

## 操作

| 操作 | 说明 |
|------|------|
| **F3** | 激活 / 关闭整个 mod（静默态显示聊天流但不抢鼠标） |
| **Ctrl+Enter**（可改） | 主动模式下弹出 / 收起原生输入框 |
| **Tab**（输入框内） | 原文 ↔ 译文来回切换 |
| **回车** | 发送当前输入（中文自动翻英文） |
| **Esc** | 收起输入框 |
| **点顶部 Tab** | 切换分组视图 |
| **拖动顶部 / 拉右下角** | 移动 / 缩放面板 |
| **清屏按钮** | 清空聊天流 |

## 安装

1. 安装 **Tempest Scripting** 组件（1.1.1 ~ 1.1.4）。
2. 用 Tempest 的「制作 mod 工具」把以下内容打包：
   - `PaladinsIME.dll` → 自动归到 `dlls/64/`
   - `ime.ini` → 放到 `ChaosGame/Config/`（DLL 自动识别）
   - `scripts/main.lua` → 放进 Tempest Scripting 的 mod scripts 目录
3. 用 Tempest launcher 启动游戏（该方式不加载 EAC）。

> 本仓库的 GitHub Actions 每次推送都会自动编译 DLL 并上传构建产物（Artifacts），可直接从 Actions 页面下载，无需本地编译。

## 配置 ime.ini

改完重启游戏生效。

### [hotkey]

```ini
main_mods=0        ; 主开关修饰键，0=无修饰
main_vk=114        ; F3
mods=2             ; 输入开关修饰键，2=Ctrl
vk=13              ; Enter
```

修饰键掩码：`ALT=1 CONTROL=2 SHIFT=4 WINDOWS=8 NO_REPEAT=16`，可相加。

### [ui]

```ini
lua=1              ; 1=Lua ImGui 覆盖层；0=旧版 Win32 窗口
edit_y_offset=0
edit_x_offset=0
edit_screen_coords=0
```

### [translate]

支持 Google / Google v2 / DeepL / 百度 / Microsoft Azure 五种接口，同一时间只启用一段（其余用 `;` 注释）。各平台语言代码写法见 ini 内注释。

```ini
enabled=1
timeout_ms=12000
provider=google
url=https://translate-pa.googleapis.com/v1/translateHtml
key=<你的 key>
from=auto
to=en
```

### [chat]

```ini
enabled=1
debug=1            ; 写 chat-debug.log，排查完可关
translate_in=1
in_from=auto
in_to=zh-CN
show_system=1
auto_translate_send=1
```

## 编译

```bat
build.bat
```

依赖 `D:\w64devkit` 的 MinGW-w64 GCC。产物：`dlls/PaladinsIME.dll` + `dlls/ime.ini`。

或使用 GitHub Actions：推送到 `main` 后自动构建，产物在 Actions 页面下载。

## 1.1.4 兼容说明

Tempest Scripting 1.1.4 把鼠标按键留给了游戏、不再喂给 ImGui（但鼠标移动仍喂）。因此 Lua 层用 FFI `GetAsyncKeyState` 直接把系统按键状态注入 ImGuiIO，恢复点击；并用 `GetCursorPos` 自绘拖动、跳过按下首帧的光标 warp，消除点击瞬间窗口跳飞。全程不改 runtime。

## 安全性

- 只读 hook 游戏聊天构建函数，校验函数头特征后再挂钩，永远转调原函数，退出时恢复字节。
- 不截屏、不调系统 OCR、不启动子进程、不注入其它进程、不改磁盘游戏文件。
- 热键用 `RegisterHotKey`，不使用低级键盘钩子。
- 网络只向配置的翻译接口发送待翻译文本；游戏线程只做内存拷贝，网络/日志在后台线程。
- 依赖仅系统库：user32 / gdi32 / imm32 / kernel32 / shell32 / winhttp / msimg32。
