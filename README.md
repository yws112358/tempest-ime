# PaladinsIME — In-Game Chat Overlay + Chinese Input + Auto Translation

> Language: **English** | [简体中文](README_CN.md)

An **ImGui chat overlay** drawn inside the game frame for Paladins. It reads chat directly from the game's own chat data stream (no screenshots, no OCR, no subprocesses), auto-translates foreign messages into your language, and supports standard Windows Chinese IMEs (Microsoft Pinyin, Sogou, QQ, Rime, etc.) with a proper candidate window. Pressing Enter can auto-translate your text before sending.

## Architecture

This is a **C engine + Lua UI** hybrid — neither pure Lua nor a standalone C window:

- **C DLL (`PaladinsIME.dll`)**: read-only hook on the game's chat-building function, calls the game's own submit function to send, performs translation requests, manages a native Win32 EDIT control (to host the IME candidate window), and exchanges data with Lua through bridge files in the temp directory.
- **Lua (`scripts/main.lua`)**: runs on the Tempest Scripting runtime; draws the ImGui chat stream, 5 tabs, friend dropdown and clear button, and sends the input slot coordinates back to C.
- **Requirement**: Tempest Scripting component (1.1.1 – 1.1.4; 1.1.4 compatibility is included).

> Why not a pure Lua text box: the Tempest Scripting runtime does not bridge IME messages (`WM_IME_*` / `WM_CHAR`) into ImGui. A candidate window needs a real Win32 window plus a caret position to appear, so input is still hosted by the native EDIT control while Lua only draws.

## Features

- **In-game overlay**: translucent ImGui panel with 5 tabs — System / Party / Team / Whisper / All.
- **Chinese IME support**: native EDIT control hosts TSF/IMM candidate windows, compatible with all major Chinese IMEs.
- **Auto translation (incoming)**: foreign messages are translated, original text can be folded out.
- **Auto translation (outgoing)**: Enter translates your text before sending (can be disabled).
- **Online friends**: whisper dropdown lists recent contacts plus online friends.
- **Command sending**: `/w name msg`, `/r name msg` (or select a friend then type), `/p`, `/t`.
- **Clear screen**: the "Clear" button on top of the panel empties the accumulated chat stream.

## Controls

| Action | Description |
|--------|-------------|
| **F3** | Activate / close the mod (silent mode shows the chat stream but does not capture mouse) |
| **Ctrl+Enter** (configurable) | Show / hide the native input box in active mode |
| **Tab** (in input box) | Toggle original ↔ translated text |
| **Enter** | Send current input (Chinese auto-translated) |
| **Esc** | Hide the input box |
| **Click top tab** | Switch chat group |
| **Drag top bar / pull bottom-right** | Move / resize the panel |
| **Clear button** | Empty the chat stream |

## Installation

1. Install the **Tempest Scripting** component (1.1.1 – 1.1.4).
2. Use Tempest's "make mod" tool to package:
   - `PaladinsIME.dll` → goes under `dlls/64/`
   - `ime.ini` → goes to `ChaosGame/Config/` (auto-detected by the DLL)
   - `scripts/main.lua` → goes into the Tempest Scripting mod scripts directory
3. Launch the game via Tempest launcher (EAC is not loaded that way).

> Every push to `main` builds the DLL via GitHub Actions and uploads it as an artifact — download it from the Actions page instead of building locally.

## Configuration (ime.ini)

Restart the game after changes.

### [hotkey]

```ini
main_mods=0        ; main toggle modifiers, 0 = none
main_vk=114        ; F3
mods=2             ; input toggle modifiers, 2 = Ctrl
vk=13              ; Enter
```

Modifier mask: `ALT=1 CONTROL=2 SHIFT=4 WINDOWS=8 NO_REPEAT=16` (additive).

### [ui]

```ini
lua=1              ; 1 = Lua ImGui overlay; 0 = legacy Win32 window
edit_y_offset=0
edit_x_offset=0
edit_screen_coords=0
```

### [translate]

Supports Google / Google v2 / DeepL / Baidu / Microsoft Azure. Enable only one block at a time (comment out the others with `;`). Language code conventions per provider are documented in the ini comments.

```ini
enabled=1
timeout_ms=12000
provider=google
url=https://translate-pa.googleapis.com/v1/translateHtml
key=<your key>
from=auto
to=en
```

### [chat]

```ini
enabled=1
debug=1            ; writes chat-debug.log, disable after troubleshooting
translate_in=1
in_from=auto
in_to=zh-CN
show_system=1
auto_translate_send=1
```

## Building

```bat
build.bat
```

Requires MinGW-w64 GCC at `D:\w64devkit`. Output: `dlls/PaladinsIME.dll` + `dlls/ime.ini`.

Or use GitHub Actions: push to `main` and download the artifact from the Actions page.

## 1.1.4 Compatibility

Tempest Scripting 1.1.4 routes mouse buttons to the game instead of ImGui (mouse movement is still forwarded). The Lua layer injects the OS button state into ImGuiIO via FFI `GetAsyncKeyState` to restore clicks, and uses `GetCursorPos` for self-managed dragging while skipping the first frame's pointer warp to stop the window from jumping on click. No runtime modification is involved.

## Safety

- Read-only hook on the game's chat-building function; verifies the function prologue before hooking, always calls the original, restores bytes on exit.
- No screenshots, no system OCR, no subprocesses, no injection into other processes, no modification of game files on disk.
- Hotkeys use `RegisterHotKey`; no low-level keyboard hooks.
- Network is limited to the configured translation endpoint; only text to translate is sent. The game thread only does memory copies; networking and logging run on background threads.
- Depends only on system libraries: user32 / gdi32 / imm32 / kernel32 / shell32 / winhttp / msimg32.
