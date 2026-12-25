## What's New / 本次更新

**English**

- **In-app translator provider switcher** — Switch translation APIs from the Lua overlay dropdown; picks auto-write back to `ime.ini`.
  - 3 built-in free providers (no key needed): Google free, Microsoft Edge free, Volcengine free.
  - Configured providers from `ime.ini` (DeepL, Baidu, Azure, Google Cloud v2) appear in the dropdown; unkeyed entries are shown as "(no api)" and disabled.
- **Bridge file relocated** — Snapshot/command bridge now lives next to `ime.ini` (same dir as `chat-debug.log`), so it works even when `%TEMP%`/`%TMP%` are undefined. A pointer file `paladins_ime_bridge.txt` lets Lua locate it reliably.
- **Reduced disk I/O** — Snapshot writes are content-hashed; unchanged content is skipped (F3-hidden panel no longer hammers disk).
- **Russian (Cyrillic) support** — Chat messages in Russian/Ukrainian/Bulgarian now auto-translate. Previously only CJK (Chinese/Japanese/Korean) triggered auto-translation; Cyrillic text was filtered out.
- **Baidu translation fixed** — Two MD5 implementation bugs caused `Invalid Sign (54001)`: length field was 4 bytes instead of MD5-spec 8-byte little-endian, and output byte order was interleaved. Both fixed.
- **Volcengine fixes** — Trailing-slash URL (307 redirect), source-language auto-detection from text content (CJK→zh, Cyrillic→ru, Latin→en).
- **Lua-mode Tab translation** — Global Tab key detection so input-box translation works while the game edit field has focus.

**中文**

- **翻译接口实时切换** — Lua 界面下拉菜单直接切换翻译 API，选择自动写回 `ime.ini`。
  - 3 个内置免费接口（无需 key）：Google 免费、Microsoft Edge 免费、Volcengine 免费。
  - `ime.ini` 配置的付费接口（DeepL、百度、Azure、Google Cloud v2）自动出现在下拉里；未填 key 的标"（未填api）"并禁用。
- **桥接文件迁移** — 快照/命令桥接文件移到 `ime.ini` 同目录（与 `chat-debug.log` 同目录），`%TEMP%`/`%TMP%` 未定义也能正常工作。新增指路文件 `paladins_ime_bridge.txt`。
- **降低磁盘 IO** — 快照内容指纹去重，内容未变时跳过写盘（F3 关闭面板不再大量读写）。
- **俄语（西里尔字母）支持** — 俄/乌/保等西里尔字母语言的消息现在能自动翻译。之前只触发中文/日文/韩文的自动翻译，西里尔字母被过滤掉了。
- **百度翻译修复** — MD5 实现有两个 bug 导致 `Invalid Sign (54001)`：长度字段只写了 4 字节（应为 MD5 规范的 8 字节小端），输出字节序交错排列。均已修复。
- **Volcengine 修复** — URL 末尾加斜杠（解决 307 重定向）；根据文本内容自动判断源语言（中文→zh，西里尔→ru，拉丁→en）。
- **Lua 模式 Tab 翻译** — 全局 Tab 键检测，输入框有焦点时也能触发 Tab 翻译。

## Notice / 注意

**English**: This release is built automatically from source by GitHub Actions. You can verify that the DLL matches the source code at this tag. The `.tempest` package here is **unsigned** (CI has no signing key) and is intended for sideload installation before the official Tempest review completes. After approval, install it from the mod list inside the Tempest launcher.

**中文**: 本版本由 GitHub Actions 从源码自动编译，你可核对 DLL 与本 tag 源码一致。此处的 `.tempest` 包为**未签名**版本（CI 无签名私钥），供正式审核前直接安装使用。审核通过后，请通过 Tempest 启动器内的模组列表下载安装。

## Install / 安装

- **English**: Download `paladins-ime-<version>.tempest` and install it directly with Tempest Launcher. Requires Tempest Scripting (1.1.1 - 1.1.4).
- **中文**: 下载 `paladins-ime-<版本>.tempest`，用 Tempest Launcher 直接安装。需同时安装 Tempest Scripting（1.1.1 ~ 1.1.4）。

## Source / 源码

https://github.com/yws112358/tempest-ime
