-- Paladins Chat Overlay —— 真正画在游戏帧里的聊天面板
-- 分工：C DLL 负责抓取/翻译/游戏内直发 + 原生 EDIT 输入；本脚本只画聊天流 UI。
-- 桥接：
--   C → Lua : paladins_ime_snapshot.txt  (M| 聊天行, S| 状态行)
--   Lua → C : paladins_ime_command.txt   (EDIT| 输入占位矩形, TAB| 切标签, SEND| 直发)

local cfg = tempest.config({ key = "CTRL+ENTER", scale = 1.0 })
local MOD = "paladins-chat-overlay"
local C = ui.C
local ffi = require("ffi")
local bor = bit.bor
local band = bit.band
local v1 = ffi.new("ImVec2")
local v2 = ffi.new("ImVec2")
local vpos = ffi.new("ImVec2")
local out = ffi.new("ImVec2")
local function vec(v, x, y) v.x, v.y = x, y; return v end

local function log(fmt, ...)
    tempest.log(string.format("[%s] " .. fmt, MOD, ...))
end

-- 桥接文件路径：优先从快照 P| 行锁定权威路径；首次探测用多候选列表。
-- C 端把桥接文件写到 ini 同目录（= ChaosGame\Config\，与 chat-debug.log 同目录），
-- 这样 TEMP/TMP 未定义时也能工作。Lua 用 FFI 拿 cwd 和 TEMP 构建候选列表。
local ffi_ok, ffi_C = pcall(ffi.C)
local kernel32 = nil
do
    local ok, k = pcall(ffi.load, "kernel32")
    if ok then
        kernel32 = k
        pcall(ffi.cdef, [[
            DWORD GetCurrentDirectoryW(DWORD nBufferLength, LPWSTR lpBuffer);
            DWORD GetTempPathW(DWORD nBufferLength, LPWSTR lpBuffer);
            DWORD GetModuleFileNameW(HMODULE hModule, LPWSTR lpFilename, DWORD nSize);
        ]])
    end
end

-- 把 WCHAR 路径转成 Lua 字符串：逐 WCHAR 取低字节（ASCII 路径够用，
-- Paladins 的 Config 目录一般无中文；若有中文路径后续可换 UTF-16→UTF-8 转换）。
local function wbuf_to_str(buf, nchars)
    local t = {}
    for i = 0, nchars - 1 do
        local c = buf[i]
        if c == 0 then break end
        t[#t + 1] = string.char(c % 256)  -- 仅处理 ASCII 路径部分
    end
    return table.concat(t)
end

-- 用 GetModuleFileNameW(NULL, ...) 拿游戏 exe 完整路径（最可靠，不依赖 cwd）。
-- exe 在 Binaries\Win64\Paladins.exe，Config 在 ..\..\ChaosGame\Config。
local function get_exe_dir()
    if not kernel32 then return nil end
    local buf = ffi.new("WCHAR[1024]")
    local n = kernel32.GetModuleFileNameW(nil, buf, 1024)
    if n > 0 and n < 1024 then
        local full = wbuf_to_str(buf, n)
        -- 去掉 exe 文件名，取目录
        local dir = full:match("^(.*)\\[^\\]*$")
        return dir
    end
    return nil
end

local function ffi_getcwd_ascii()
    if not kernel32 then return nil end
    local buf = ffi.new("WCHAR[260]")
    local n = kernel32.GetCurrentDirectoryW(260, buf)
    if n > 0 and n < 260 then return wbuf_to_str(buf, n) end
    return nil
end

local function ffi_gettemp_ascii()
    if not kernel32 then return nil end
    local buf = ffi.new("WCHAR[260]")
    local n = kernel32.GetTempPathW(260, buf)
    if n > 0 and n < 260 then return wbuf_to_str(buf, n) end
    return nil
end

-- 候选路径列表：按优先级排列，第一个能打开快照的胜出。
-- 1) P| 行锁定的权威路径（一旦设置就固定）
-- 2) 从 exe 路径推导 Config 目录（最可靠，不依赖 cwd）
-- 3) cwd 的常见相对位置（兜底）
-- 4) cwd 本身
-- 5) TEMP（旧版本兼容）
local locked_bridge_dir = nil   -- 从快照 P| 行锁定的权威路径
local function build_candidates()
    local cands = {}
    if locked_bridge_dir then cands[#cands + 1] = locked_bridge_dir end

    -- 2) 从 exe 路径推导：exe 在 Binaries\Win64\，Config 在 ..\..\ChaosGame\Config
    local exe_dir = get_exe_dir()
    if exe_dir then
        cands[#cands + 1] = exe_dir .. "\\..\\..\\ChaosGame\\Config"
        cands[#cands + 1] = exe_dir .. "\\..\\..\\..\\ChaosGame\\Config"
    end

    -- 3) cwd 的常见相对位置
    local cwd = ffi_getcwd_ascii() or "."
    cands[#cands + 1] = cwd .. "\\..\\..\\Config"           -- ChaosGame\Binaries\Win64 -> ChaosGame\Config
    cands[#cands + 1] = cwd .. "\\..\\..\\..\\ChaosGame\\Config"
    cands[#cands + 1] = cwd                                   -- exe 目录

    -- 4) TEMP（旧版本兼容）
    local tmp = ffi_gettemp_ascii() or os.getenv("TEMP") or os.getenv("TMP")
    if tmp then
        tmp = tmp:gsub("\\+$", "")
        cands[#cands + 1] = tmp
    end
    return cands
end

local PATH_SNAP = nil   -- 每次轮询时根据候选列表解析
local PATH_CMD = nil
local diag_resolved = false   -- 只打一次诊断日志

-- 读指路文件 paladins_ime_bridge.txt（C 端写到 TEMP 和 ini 同目录）。
-- 文件内容只有一行：桥接目录绝对路径。Lua 沙箱可能不允许 ffi.load("kernel32")，
-- 无法自己推导 Config 目录，所以靠这个指路文件。
local function read_bridge_pointer()
    local tmp = os.getenv("TEMP") or os.getenv("TMP") or "."
    local cands = {
        tmp .. "\\paladins_ime_bridge.txt",
        ".\\paladins_ime_bridge.txt",
        "paladins_ime_bridge.txt",
    }
    for _, p in ipairs(cands) do
        local f = io.open(p, "r")
        if f then
            local dir = f:read("*l")
            f:close()
            if dir and dir ~= "" then
                dir = dir:gsub("\\+$", "")
                return dir
            end
        end
    end
    return nil
end

local function resolve_bridge_paths()
    -- 优先读指路文件（C 端写到 TEMP 和 ini 同目录）
    local pointer = read_bridge_pointer()
    if pointer then
        local snap = pointer .. "\\paladins_ime_snapshot.txt"
        local f = io.open(snap, "r")
        if f then
            f:close()
            PATH_SNAP = snap
            PATH_CMD = pointer .. "\\paladins_ime_command.txt"
            if not diag_resolved then
                log("bridge resolved via pointer: %s", pointer)
                diag_resolved = true
            end
            return true
        end
    end

    -- 兜底：候选路径列表探测
    local cands = build_candidates()
    for idx, dir in ipairs(cands) do
        local snap = dir .. "\\paladins_ime_snapshot.txt"
        local f = io.open(snap, "r")
        if f then
            f:close()
            PATH_SNAP = snap
            PATH_CMD = dir .. "\\paladins_ime_command.txt"
            if not diag_resolved then
                log("bridge resolved: cand[%d]=%s -> %s", idx, dir, snap)
                diag_resolved = true
            end
            return true
        else
            if not diag_resolved then
                log("bridge miss: cand[%d]=%s", idx, dir)
            end
        end
    end
    if not diag_resolved then
        log("bridge ALL CANDIDATES MISSED; pointer=%s cwd=%s temp=%s",
            tostring(pointer), tostring(ffi_getcwd_ascii()), tostring(ffi_gettemp_ascii()))
    end
    return false
end

local TABS = { "系统", "组队", "队伍", "私聊", "综合" }
local ALL_TAB = 5
local cur_tab = ALL_TAB   -- 默认综合

local messages = {}
local state_active = false       -- 来自 C 的 S| 状态：原生 EDIT 是否激活
local state_visible = true       -- 来自 C 的 S| 状态：F3 面板开关（默认开）
local last_poll = 0
local capture_ours = false
local diag_next = 0              -- 诊断：激活态每 2 秒汇总一次输入状态
local diag_down = 0              -- 2 秒内 igIsMouseDown 为真的帧数（只读，不消费边沿）
local diag_press = 0             -- 2 秒内左键"按下"次数（down 由假变真的跳变）
local diag_was_down = false
local diag_sys_down = 0          -- 2 秒内系统左键按下的帧数（GetAsyncKeyState）
local diag_sys_press = 0         -- 2 秒内系统左键按下次数
local diag_sys_was_down = false
local diag_tab_clicks = 0          -- 2 秒内 igButton 返回 true 的次数（真实标签/控件点击）
local diag_enter = 0               -- 2 秒内系统层回车(Enter/小键盘Enter)按下次数
local diag_enter_was_down = false
local last_sys_down = false       -- 系统左键上一次状态，用于检测按下/抬起边沿
local inject_ok = false           -- 1.1.4: 鼠标按键注入 ImGui 是否成功
local inject_err = ""
local user32 = nil
local user32_ok, user32_err = pcall(function()
    user32 = ffi.load("user32")
    ffi.cdef[[
    short GetAsyncKeyState(int vKey);
    typedef struct tagPOINT { long x; long y; } POINT;
    int GetCursorPos(POINT *lpPoint);
    typedef struct { unsigned int cbSize; unsigned int flags; void *hCursor; POINT ptScreenPos; } CURSORINFO;
    int GetCursorInfo(CURSORINFO *pci);
    ]]
end)
if not user32_ok then
    log("GetAsyncKeyState unavailable: %s", tostring(user32_err))
end

-- 1.1.4 的 runtime 只把鼠标移动喂给 ImGui，鼠标按键留给了游戏（诊断证实
-- sysPress>0 但 imgPress=0）。这里在每帧绘制前用系统按键状态补全 ImGuiIO 的左键：
--   MouseDown    持续量 → IsMouseDown，igButton 按住态
--   MouseClicked 边沿量 → IsMouseClicked，igButton 的点击触发（必须显式给，NewFrame 已跑过）
--   MouseReleased边沿量 → 释放判定
-- MouseDownDuration 不手写，交给 ImGui 从 MouseDown 逐帧推导，否则窗口拖动/缩放会失效。
-- 坐标仍取 io.DisplaySize（随分辨率动态取值，不锁定 1366/1080 任何固定值）。
local function inject_mouse_buttons()
    if not (state_visible and state_active and user32_ok) then
        last_sys_down = false
        dragging = false
        return
    end
    local ok, io = pcall(C.igGetIO)
    if not ok or not io then return end
    local okKey, sysDown = pcall(function()
        return band(user32.GetAsyncKeyState(0x01), 0x8000) ~= 0
    end)
    if not okKey then return end

    local clicked = sysDown and not last_sys_down
    local released = (not sysDown) and last_sys_down
    last_sys_down = sysDown

    local okSet, err = pcall(function()
        io.MouseDown[0] = sysDown
        io.MouseClicked[0] = clicked
        io.MouseReleased[0] = released
        -- 系统光标被 FPS 隐藏时开 ImGui 软件光标，否则关闭以避免重影。
        io.MouseDrawCursor = not system_cursor_visible()
    end)
    inject_ok = okSet
    if not okSet then inject_err = tostring(err) end
end

local last_input_rect = nil      -- 上次发给 C 的输入占位矩形 {x,y,w,h}
-- wolper 式自维护窗口位置：1.1.4 捕获指针会 warp 光标，污染 ImGui 原生标题栏
-- 拖动（点击瞬间窗口跳飞）。改为自己维护位置 + 自绘拖拽条，跳过按下后的异常帧。
local win_x = nil
local win_y = nil
local drag_skip_until = 0
local sys_pt = ffi.new("POINT")
local cursor_info = ffi.new("CURSORINFO")
local dragging = false
local drag_last_x, drag_last_y = 0, 0
local function get_cursor()
    if pcall(function() return user32.GetCursorPos(sys_pt) end) then
        return tonumber(sys_pt.x), tonumber(sys_pt.y)
    end
    return nil, nil
end
-- FPS 游戏会用 ShowCursor(FALSE) 隐藏系统光标并锁定它控制视角；此时若 ImGui 软件
-- 光标也关着，操作面板就完全看不到指针。读系统光标的 CURSOR_SHOWING 标志决定：
-- 系统光标隐藏 → 开 ImGui 软件光标；系统光标可见 → 关软件光标（避免重影）。
local function system_cursor_visible()
    if not user32_ok then return true end
    cursor_info.cbSize = ffi.sizeof("CURSORINFO")
    local ok = pcall(function() return user32.GetCursorInfo(cursor_info) end)
    if not ok then return true end
    return band(cursor_info.flags, 0x0001) ~= 0   -- CURSOR_SHOWING
end
local whisper_list = {}          -- 最近私聊对象（来自 C 快照 W| 行）
local whisper_target = ""        -- 当前选中的私聊对象
local show_online_friends = true
local last_active_tab = ALL_TAB -- 上次激活态打开的标签（默认综合）
local whisper_candidates = {}    -- 最近私聊 + 在线好友合并后的候选
local whisper_picker_open = false
local stick_bottom = true        -- 聊天流是否跟随最新（用户上滚后暂停）

-- ---- 翻译接口下拉菜单（来自 C 快照 T| 行）----
-- tr_providers: { {key=, label=, filled=bool}, ... }；tr_active_key: 当前选中的 key
-- C 端快照格式：T|<activeKey>|key1:label1:filled1|key2:label2:filled2|...
local tr_providers = {}
local tr_active_key = ""
local tr_picker_open = false     -- 下拉菜单是否展开

-- ---- 在线好友读取：精简自 simple-chat-scripts/lib/friends.lua ----
local UPTRP = ffi.typeof("uintptr_t *")
local function ptr_at(a)
    if not a or a == 0 then return 0 end
    return tonumber(ffi.cast(UPTRP, a)[0]) or 0
end

local FRIEND_SIGS = {
    social_manager = "48 8B 05 ? ? ? ? 48 85 C0 74 14 48 8B 80 40 03 00 00 48 85 C0 74 08 48 8B 80 88 00 00 00 C3 33 C0 C3",
    friend_record  = "4C 8B DC 57 48 83 EC 60 49 C7 43 C0 FE FF FF FF 49 89 5B 10 49 89 6B 18 49 89 73 20",
    friend_request = "40 53 48 83 EC 20 48 8B D9 48 8B 49 10 48 8B 01 FF 50 10 84 C0 74 15 48 8B 4B 10 BA 63 7F 40 81",
}
local PRESENCE_OFFLINE = 0x104
local friend_reader = {
    tried = false, ready = false, tried_at = 0,
    addrs = {}, client_global = nil, fa_off = nil,
    profiles = {}, walk_id = 0,
    last_refresh = -1e9, last_build = 0,
}
local online_friends = {}

-- ---- 中文字体（帧外 tempest.queue 加载，避免字体图集重建帧崩溃）----
local body_font = nil
local font_ready = false
local font_queued = false

local function has_context()
    local ok, ctx = pcall(C.igGetCurrentContext)
    return ok and ctx ~= nil
end

local function load_font()
    font_queued = false
    if not ui.ready() or not has_context() then return end
    local path = (os.getenv("WINDIR") or "C:\\Windows") .. "\\Fonts\\msyh.ttc"
    local f = io.open(path, "rb")
    if not f then font_ready = true; return end
    f:close()
    local ok, font = pcall(ui.add_font, path, 16, { ranges = {
        0x20, 0x7e, 0xa0, 0xff, 0x300, 0x36f, 0x400, 0x4ff,
        0x2000, 0x206f, 0x3000, 0x303f, 0x4e00, 0x9fff, 0xff00, 0xffef,
    } })
    if ok and font then body_font = font; log("font loaded")
    else log("font add failed: %s", tostring(font)) end
    font_ready = true
end

-- 快照：M|tab|id|out|sender|target|text|trState ；S|active|curTab|...
local function parse_snapshot()
    -- 首次或路径未锁定时，先按候选列表探测快照文件位置。
    if not PATH_SNAP then
        if not resolve_bridge_paths() then return end
    end
    local f = io.open(PATH_SNAP, "r")
    if not f then
        -- 上次能打开现在打不开了（目录被切走）：清掉路径，下一帧重新探测
        PATH_SNAP = nil
        PATH_CMD = nil
        return
    end
    local fresh = {}
    local fresh_whisper = {}
    for line in f:lines() do
        -- P|<桥接目录绝对路径>：C 告知权威路径，Lua 锁定后续读写位置。
        local pDir = line:match("^P|(.*)$")
        if pDir then
            pDir = pDir:gsub("\\+$", "")
            if pDir ~= "" and pDir ~= locked_bridge_dir then
                locked_bridge_dir = pDir
                -- 立即切到权威路径（不等下一帧）
                PATH_SNAP = pDir .. "\\paladins_ime_snapshot.txt"
                PATH_CMD = pDir .. "\\paladins_ime_command.txt"
            end
        else
        local active, visible = line:match("^S|(%d+)|(%d+)")
        if active then
            state_active = (active == "1")
            state_visible = (visible ~= "0")
        else
            -- T|activeKey|key1:label1:filled1|key2:label2:filled2|...
            local tHead = line:match("^T|([^|]*)|(.*)$")
            if tHead then
                tr_active_key = tHead
                local fresh_providers = {}
                for seg in line:sub(#("T|" .. tHead .. "|") + 1):gmatch("([^|]*)") do
                    if seg and seg ~= "" then
                        local key, label, filled = seg:match("^([^:]*):([^:]*):(%d+)$")
                        if key then
                            fresh_providers[#fresh_providers + 1] = {
                                key = key,
                                label = label,
                                filled = (filled == "1"),
                            }
                        end
                    end
                end
                if #fresh_providers > 0 then tr_providers = fresh_providers end
            else
                local name = line:match("^W|([^|]*)$")
                if name and name ~= "" then
                    local dup = false
                    for _, n in ipairs(fresh_whisper) do if n == name then dup = true; break end end
                    if not dup then fresh_whisper[#fresh_whisper + 1] = name end
                else
                    local tabStr, id, out, sender, target, rest =
                        line:match("^M|(%d+)|(%d+)|(%d+)|([^|]*)|([^|]*)|(.*)$")
                    if tabStr then
                        local text = rest:match("^(.*)|%d+$") or rest
                        fresh[#fresh + 1] = {
                            tab = tonumber(tabStr) or 1,
                            id = tonumber(id) or 0,
                            out = out == "1",
                            sender = sender or "",
                            target = target or "",
                            text = text or "",
                        }
                    end
                end
            end
        end
        end
    end
    f:close()
    messages = fresh
    table.sort(messages, function(a, b) return a.id < b.id end)

    -- cur_tab 完全由本地点击管理；不回写快照的 curTab，
    -- 否则每 120ms 会把用户刚点的标签覆盖回去（标签"锁死"的根因）。

    whisper_list = fresh_whisper
    rebuild_whisper_candidates()
end

local function write_command(cmd)
    if not PATH_CMD then return end   -- 路径未锁定时不写（等下一帧 parse_snapshot 锁定）
    local tmp = PATH_CMD .. ".tmp"
    local f = io.open(tmp, "w")
    if not f then return end
    f:write(cmd, "\n")
    f:close()
    os.rename(tmp, PATH_CMD)
end

-- 把输入占位框的屏幕坐标发给 C，让原生 EDIT 覆盖对齐
local function push_input_rect(x, y, w, h)
    -- 宽高非法时不写，避免把 C 端坐标污染成 0x0（那会导致 Ctrl+Enter 激活被拒）
    if w < 80 or h < 12 then return end
    if not (last_input_rect and last_input_rect[1] == x and last_input_rect[2] == y
            and last_input_rect[3] == w and last_input_rect[4] == h) then
        last_input_rect = { x, y, w, h }
        write_command(string.format("EDIT|%d|%d|%d|%d", x, y, w, h))
        log("EDIT rect -> %d,%d %dx%d", x, y, w, h)
    end
end

local function init_friend_reader(now)
    local fr = friend_reader
    if fr.tried then return fr.ready end
    if now - fr.tried_at < 1.0 then return false end
    if type(memory) ~= "table" then
        log("friend reader unavailable: memory API missing")
        return false
    end
    fr.tried_at = now
    fr.tried = true

    for name, pattern in pairs(FRIEND_SIGS) do
        local ok, hits = pcall(memory.scan, pattern, 2)
        local hitCount = (ok and type(hits) == "table") and #hits or -1
        if ok and hitCount == 1 then
            fr.addrs[name] = hits[1]
        else
            log("friend sig %s matched %d", name, hitCount)
        end
    end
    if not fr.addrs.friend_record or not fr.addrs.social_manager then
        log("friend reader unavailable: required signatures missing")
        return false
    end

    local at = fr.addrs.friend_record + 46
    pcall(function()
        if memory.read_u8(at) == 0x48 and memory.read_u8(at + 1) == 0x8B and memory.read_u8(at + 2) == 0x05 then
            fr.client_global = at + 7 + memory.read_i32(at + 3)
        end
    end)
    if not fr.client_global then
        log("friend reader unavailable: client global not found")
        return false
    end
    fr.ready = true
    log("friend reader ready")
    return true
end

local function friend_manager()
    local fr = friend_reader
    if not fr.ready or not fr.client_global then return nil end
    local okmgr, client = pcall(memory.read_ptr, fr.client_global)
    if not okmgr or not client or client == 0 then return nil end
    local ok2, mgr = pcall(memory.read_ptr, client + 0x490)
    if not ok2 or not mgr or mgr == 0 then return nil end
    return mgr
end

local function refresh_friends(now)
    if not friend_reader.ready or not friend_reader.addrs.friend_request then return false end
    if now - friend_reader.last_refresh < 3.0 then return false end
    local mgr = friend_manager()
    if not mgr then return false end
    friend_reader.last_refresh = now
    local ok = pcall(memory.call, friend_reader.addrs.friend_request, mgr)
    log("friend refresh requested: %s", tostring(ok))
    return ok
end

local function read_friend_profile(player)
    local profile = friend_reader.profiles[player]
    if profile then return profile end
    profile = {}
    local obj = tempest.object(player)
    if obj then
        local okn, name = pcall(function() return obj.m_sName end)
        if okn and name and name ~= "" then profile.name = tostring(name) end
    end
    if profile.name then friend_reader.profiles[player] = profile end
    return profile
end

local function build_online_friends(now)
    -- 刷新请求只是让服务器推 presence，不应清空已缓存列表；列表构建失败时保留旧数据。
    local new_friends = {}
    if not init_friend_reader(now) then return end
    if now - friend_reader.last_build < 2.0 then return end
    friend_reader.last_build = now

    local ok, social = pcall(memory.call, friend_reader.addrs.social_manager)
    if not ok or not social or social == 0 then return end
    if not friend_reader.fa_off then
        local o, prop
        pcall(function()
            o = tempest.object(social)
            prop = o and o:prop("m_AllFriends")
            friend_reader.fa_off = prop and prop.offset
        end)
        if not friend_reader.fa_off then
            log("friend reader unavailable: m_AllFriends offset missing")
            return
        end
    end

    local ok, arr = pcall(ptr_at, social + friend_reader.fa_off)
    local ok2, n2 = pcall(memory.read_u32, social + friend_reader.fa_off + 8)
    if not ok or not ok2 then return end
    arr = arr or 0
    local n = n2 or 0
    if arr == 0 or n == 0 or n > 20000 then return end

    friend_reader.walk_id = friend_reader.walk_id + 1
    local guard = math.min(n, 5000)
    for i = 0, guard - 1 do
        local player = ptr_at(arr + i * 8)
        if player ~= 0 then
            local orec, rec = pcall(memory.call, friend_reader.addrs.friend_record, player)
            local pres = orec and rec and rec ~= 0 and ptr_at(rec + 0x10) or 0
            local offline = true
            if pres ~= 0 then
                local ooff, flag = pcall(memory.read_u8, pres + PRESENCE_OFFLINE)
                offline = not ooff or (flag or 0) ~= 0
            end
            local oprof, profile = pcall(read_friend_profile, player)
            profile = oprof and profile or {}
            if profile.name then
                profile.seen = friend_reader.walk_id
                friend_reader.profiles[player] = profile
                if not offline then new_friends[#new_friends + 1] = profile.name end
            end
        end
    end
    if n <= guard then
        for ptr, profile in pairs(friend_reader.profiles) do
            if profile.seen ~= friend_reader.walk_id then friend_reader.profiles[ptr] = nil end
        end
    end
    table.sort(new_friends)
    if #new_friends > 0 or #online_friends == 0 then online_friends = new_friends end
end

local function rebuild_whisper_candidates()
    local seen = {}
    whisper_candidates = {}
    local function add(name)
        if not name or name == "" or seen[name] then return end
        seen[name] = true
        whisper_candidates[#whisper_candidates + 1] = name
    end
    for _, name in ipairs(whisper_list) do add(name) end
    if show_online_friends then
        for _, name in ipairs(online_friends) do add(name) end
    end
end

-- 选中的标签：静默态永远看综合；激活态恢复用户上次打开的标签。
local function effective_tab()
    if not state_active then return ALL_TAB end
    return last_active_tab
end

local function draw()
    if not ui.ready() or not has_context() then return end
    if not state_visible then return end   -- F3 关闭：整个面板不画

    local pushed = false
    if body_font then
        local okp = pcall(C.igPushFont, body_font)
        if okp then
            pushed = true
            local okc, cur = pcall(C.igGetFont)
            if not okc or cur == nil then C.igPopFont(); return end
        end
    end

    local s = cfg.scale or 1.0
    local io = C.igGetIO()
    local sw = (io and io.DisplaySize and io.DisplaySize.x) or 1366
    local sh = (io and io.DisplaySize and io.DisplaySize.y) or 768
    local winW, winH = 440 * s, 420 * s
    local winX = math.max(0, sw - winW - 16)
    -- 自维护位置：首次用默认右上角，之后用拖拽累积的值，始终钳制在屏幕内（随分辨率动态）。
    if not win_x then win_x = winX end
    if not win_y then win_y = 40 end
    win_x = math.max(0, math.min(win_x, sw - winW))
    win_y = math.max(0, math.min(win_y, sh - winH))
    C.igSetNextWindowPos(vec(v1, win_x, win_y), ui.Cond.Always, vec(v2, 0, 0))
    C.igSetNextWindowSize(vec(v2, winW, winH), ui.Cond.FirstUseEver)

    -- 静默态：NoTitleBar + NoBackground + 禁交互 → 只看得到文字。
    -- 激活态：半透明面板；NoMove 让拖动走自绘拖拽条（避开 1.1.4 warp 造成的点击瞬移），
    -- 但保留原生 resize 手柄，不倒退缩放功能。
    local flags = bor(
        ui.WindowFlags.NoMove or 0,
        ui.WindowFlags.NoSavedSettings or 0)
    local bg_alpha
    if state_active then
        bg_alpha = 0.78
    else
        bg_alpha = 1.0
        flags = bor(flags,
            ui.WindowFlags.NoTitleBar or 0, ui.WindowFlags.NoBackground or 0,
            ui.WindowFlags.NoScrollbar or 0, ui.WindowFlags.NoInputs or 0)
    end
    pcall(C.igSetNextWindowBgAlpha, bg_alpha)

    local visible = C.igBegin("Paladins Chat##overlay", nil, flags)
    if not visible then
        -- 静默态偶尔 igBegin 返回 false：用已知位置发一个合法输入槽坐标，
        -- 保证 C 端始终有 EDIT 位置，Ctrl+Enter 能激活。
        C.igEnd()
        if pushed then C.igPopFont() end
        push_input_rect(math.floor(winX + 10 * s),
                        math.floor(40 + winH - 26 * s - 8 * s),
                        math.floor(winW - 20 * s), math.floor(26 * s))
        return
    end
    do
        C.igGetWindowPos(vpos)
        local wx, wy = vpos.x, vpos.y
        C.igGetWindowSize(vpos)
        local ww, wh = vpos.x, vpos.y
        local contentLeft = wx + 10 * s
        local contentW = ww - 20 * s

        if state_active then
            -- 自绘顶部拖拽条：完全用系统鼠标状态，不依赖 1.1.4 失效的 ImGui active。
            -- 命中判定用 ImGui 同源坐标(ui.mouse)，位移量用 GetCursorPos 帧间差：
            --   全屏时两套坐标原点都是 (0,0)，窗口模式下原点差一个窗口左上偏移，
            --   若仍用屏幕坐标去比窗口位置会判不中 → 这就是用户"拖不动"的根因。
            -- 拖动条命中判定：ImGui 同源坐标，覆盖整个窗口顶部 26*s（标题栏区）。
            local okmBar, mxBar, myBar = pcall(ui.mouse)
            if okmBar and user32_ok then
                local inBar = mxBar >= wx and mxBar <= wx + ww and myBar >= wy and myBar <= wy + 26 * s
                local sysDown = band(user32.GetAsyncKeyState(0x01), 0x8000) ~= 0
                if sysDown and inBar then
                    local cx, cy = get_cursor()
                    if cx and cy then
                        if not dragging then
                            dragging = true
                            drag_last_x, drag_last_y = cx, cy  -- 首帧只记基准，吃掉 warp 跳变
                        else
                            local dx, dy = cx - drag_last_x, cy - drag_last_y
                            drag_last_x, drag_last_y = cx, cy
                            if math.abs(dx) < 100 and math.abs(dy) < 100 then
                                win_x = (win_x or 0) + dx
                                win_y = (win_y or 0) + dy
                            end
                        end
                    end
                else
                    dragging = false
                end
            end
            -- 拖动区 Dummy 纯布局（不参与导航/焦点，避免抢走 EDIT 焦点导致回车发不出去）。
            C.igSetCursorScreenPos(vec(v1, wx, wy))
            pcall(C.igDummy, vec(v1, ww, 26 * s))

            -- 标签 + 清屏按钮同行：先从内容宽度里预留清屏按钮，避免按钮溢出窗口被裁剪。
            C.igSetCursorScreenPos(vec(v1, contentLeft, wy + 26 * s))
            local gap = 2 * s
            local clearW = 46 * s
            local tabW = (contentW - gap * 4 - clearW - 6 * s) / 5
            for i = 1, 5 do
                local label = TABS[i] .. (i == cur_tab and " *" or "")
                if C.igButton(label, vec(v1, tabW, 22 * s)) then
                    diag_tab_clicks = diag_tab_clicks + 1
                    write_command("TAB|" .. tostring(i))
                    cur_tab = i
                    last_active_tab = i
                end
                if i < 5 then C.igSameLine(0, gap) end
            end
            -- 清屏按钮：紧贴标签行末尾（内容区内，不会被窗口裁剪）。
            C.igSameLine(0, 6 * s)
            if C.igButton("清屏", vec(v1, clearW, 22 * s)) then
                messages = {}                 -- Lua 本地先清空，立即见效
                stick_bottom = true
                write_command("CLEAR|1")      -- C 端清空缓冲，防快照回填
                log("clear screen requested")
            end
            C.igNewLine()

            -- 翻译接口下拉：内置 3 个免费接口 + ini providers= 行列出的接口。
            -- 未填 key 的 ini 接口标"（未填api）"且禁用；选中即发 SETTRANSL|key 实时切换。
            do
                C.igGetCursorScreenPos(out)
                local px, py = out.x, out.y
                local ph = 20 * s
                -- 当前选中项的显示名
                local cur_label = "翻译接口: (无)"
                for _, p in ipairs(tr_providers) do
                    if p.key == tr_active_key then cur_label = "翻译接口: " .. p.label; break end
                end
                local pickerW = math.max(200 * s, math.min(contentW - 20 * s, 360 * s))
                if C.igButton(cur_label .. " ##tr_pick", vec(v1, pickerW, ph)) then
                    tr_picker_open = not tr_picker_open
                end
                if tr_picker_open then
                    C.igSetNextWindowPos(vec(v1, px, py + ph + 2 * s), ui.Cond.Always, vec(v2, 0, 0))
                    local menuH = math.min(#tr_providers * (ph + 2 * s) + 10 * s, 300 * s)
                    if C.igBegin("##tr_picker", nil, bor(ui.WindowFlags.NoTitleBar or 0,
                            ui.WindowFlags.NoMove or 0, ui.WindowFlags.NoResize or 0,
                            ui.WindowFlags.NoSavedSettings or 0, ui.WindowFlags.ToolWindow or 0)) then
                        C.igTextUnformatted("翻译接口（实时切换）:", nil)
                        for _, p in ipairs(tr_providers) do
                            local item_label
                            if p.filled then
                                item_label = (p.key == tr_active_key and "[v] " or "") .. p.label
                            else
                                item_label = p.label .. " （未填api）"
                            end
                            -- 统一用 igButton 渲染（保证所有项高度/宽度/居中一致）。
                            -- 未填 api 的项：按钮仍渲染，但 clicked 不触发切换（视觉上是可点按钮但无动作）。
                            local clicked = C.igButton(item_label, vec(v1, pickerW - 16 * s, ph))
                            if clicked and p.filled then
                                write_command("SETTRANSL|" .. p.key)
                                tr_picker_open = false
                                log("switch translate provider -> %s", p.key)
                            end
                        end
                    end
                    C.igEnd()
                end
            end
            C.igNewLine()

            -- 私聊标签：用一个按钮做下拉；列表里有最近私聊 + 在线好友。
            if cur_tab == 4 then
                C.igGetCursorScreenPos(out)
                local bx, by = out.x, out.y
                local pw = math.max(140 * s, math.min(220 * s, contentW - 40 * s))
                local ph = 20 * s
                local label = (whisper_target ~= "" and whisper_target or "选择私聊对象") .. " ##"
                if C.igButton("在线", vec(v1, 36 * s, ph)) then show_online_friends = not show_online_friends end
                C.igSameLine(0, 6 * s)
                if C.igButton(label, vec(v1, pw, ph)) then
                    whisper_picker_open = not whisper_picker_open
                    rebuild_whisper_candidates()
                    if whisper_picker_open then
                        friend_reader.last_refresh = -1e9
                        pcall(refresh_friends, os.clock() + 3.1)
                    end
                end
                C.igSameLine(0, 6 * s)
                if whisper_picker_open then
                    C.igSetNextWindowPos(vec(v1, bx, by + ph + 2 * s), ui.Cond.Always, vec(v2, 0, 0))
                    if C.igBegin("##whisper_picker", nil, bor(ui.WindowFlags.NoTitleBar or 0,
                            ui.WindowFlags.NoMove or 0, ui.WindowFlags.NoResize or 0,
                            ui.WindowFlags.NoSavedSettings or 0, ui.WindowFlags.ToolWindow or 0)) then
                        C.igTextUnformatted("私聊对象 (最近 + " .. (show_online_friends and "在线好友" or "仅最近") .. "):", nil)
                        if #whisper_candidates == 0 then
                            C.igTextUnformatted("(暂无/读取失败；稍等刷新生效或看 tempest 日志)", nil)
                        end
                        for _, name in ipairs(whisper_candidates) do
                            if name ~= "" then
                                local selected = (name == whisper_target)
                                if C.igButton(selected and ("[v] " .. name) or name, vec(v1, pw - 12 * s, ph)) then
                                    whisper_target = name
                                    write_command("REPLYTO|" .. name)
                                    whisper_picker_open = false
                                end
                            end
                        end
                    end
                    C.igEnd()
                end
                C.igNewLine()
            end
        end

        -- 消息列表：综合 = 系统+组队+队伍+私聊；其他 = 单标签
        -- 静默态直接从 draw list 画文字，不产生任何窗口底板/边框。
        local inH = 26 * s   -- 输入槽固定高度（静默态也要算，保证 EDIT 坐标合法）
        local cur_tab = effective_tab()
        local visibleMessages = {}
        for _, m in ipairs(messages) do
            if cur_tab == ALL_TAB then
                if m.tab >= 1 and m.tab <= 4 then visibleMessages[#visibleMessages + 1] = m end
            elseif m.tab == cur_tab then
                visibleMessages[#visibleMessages + 1] = m
            end
        end

        local function messageLine(m)
            -- 统一显示真实玩家名，不再用"我"这种归属泛称：
            -- 之前 out=1 一律显示">> 我:"，而 C 抓取时部分消息 out 被误标、sender 为空，
            -- 导致非自己的消息也显示成"我:"。现在优先 sender，收到消息用 sender、
            -- 自己发出的用 target（对方），都没有才用 "?"。
            local who = m.sender
            if who == "" then who = m.target end
            if who == "" then who = "?" end
            return who .. ": " .. m.text
        end

        if state_active then
            -- 激活态：child 自然排在标签之后（不硬设 cursor，避免压住标签/标题）。
            C.igGetContentRegionAvail(out)
            local childH = math.max(80, out.y - inH - 6 * s)
            ui.child("##chatlog", contentW, childH, nil, function()
                -- 内容贴底：消息从窗体底部向上堆，与游戏原生聊天一致。
                -- 不足一屏时手动把首行下移到底部；超出一屏时从顶部画，靠滚动 stick 到底。
                local lineH = 18 * s
                local startY = math.max(0, childH - #visibleMessages * lineH - 4 * s)
                C.igSetCursorPos(vec(v1, 6 * s, startY))
                for _, m in ipairs(visibleMessages) do
                    C.igTextUnformatted(messageLine(m), nil)
                end

                -- 滚动：默认停最新（新消息在下方出现）；用户上滚看历史后暂停跟随。
                -- 滚轮方向按 Windows 原生：MouseWheel>0 向上滚（看旧消息）。
                if ui.scroll_max_y and ui.scroll_y and ui.set_scroll_y then
                    C.igGetWindowPos(vpos)
                    local cwx, cwy = vpos.x, vpos.y
                    C.igGetWindowSize(vpos)
                    local dio = C.igGetIO()
                    if dio and dio.MouseWheel and dio.MouseWheel ~= 0 and dio.MousePos and
                       dio.MousePos.x >= cwx and dio.MousePos.x <= cwx + vpos.x and
                       dio.MousePos.y >= cwy and dio.MousePos.y <= cwy + vpos.y then
                        local maxY = ui.scroll_max_y()
                        -- 向上滚(MouseWheel>0)要减小 Y（看更旧），故用减号
                        local target = math.max(0, math.min(maxY,
                            ui.scroll_y() - dio.MouseWheel * 20 * s))
                        ui.set_scroll_y(target)
                        stick_bottom = (target >= maxY - 8)
                    end
                    -- 仅在跟随模式下置底；+1 是参考库稳定做法，保证最后一行完整可见。
                    if stick_bottom then ui.set_scroll_y(ui.scroll_max_y() + 1) end
                end
            end)
        else
            -- 静默态：无标题栏/无背景，文字贴着窗口底部（输入槽上方）显示，
            -- 与激活态/游戏原生一致：最新在下方，旧消息往上顶。
            local lineH = 18 * s
            local maxLines = math.max(1, math.floor((wh - inH - 12 * s) / lineH))
            local start = math.max(1, #visibleMessages - maxLines + 1)
            local drawn = math.max(0, #visibleMessages - start + 1)
            local topY = wy + wh - inH - 8 * s - drawn * lineH
            C.igSetCursorScreenPos(vec(v1, contentLeft, math.max(wy + 4 * s, topY)))
            for idx = start, #visibleMessages do
                C.igTextUnformatted(messageLine(visibleMessages[idx]), nil)
            end
        end

        -- 输入占位框：坐标 = 窗口内边距 + 内容区底部。
        -- 静默态也计算并发送坐标，让 C 端始终有 EDIT 位置，Ctrl+Enter 一按即可激活。
        -- 只有激活态才真正画 invisible button（静默态不产生任何可交互控件）。
        local rx = math.floor(contentLeft)
        local ry = math.floor(wy + wh - inH - 8 * s)
        local inW = math.floor(contentW)
        if state_active then
            C.igSetCursorScreenPos(vec(v1, rx, ry))
            C.igInvisibleButton("##inputslot", vec(v1, inW, math.floor(inH)), 0)
        end
        push_input_rect(rx, ry, inW, math.floor(inH))
    end
    C.igEnd()
    if pushed then C.igPopFont() end
end

-- Tempest Scripting 1.1.3+ 改了帧调度：没有 on_draw handler 且未 capture 时会进入 idle，
-- 进入 idle 后 WndProc 不再把鼠标消息喂给 ImGui，重新激活时状态也不连续。
-- 本 mod 必须常驻一个 on_draw handler（静默态也不注销），让新 runtime 始终构建帧并喂消息。
-- 1.1.4 下不要在激活态每帧重复调用 ui.capture(true)：这会反复重置 ImGui 光标状态，
-- 造成标签点不了、窗口拖不动、鼠标重影。只在状态切换时 capture 一次即可。
local function draw_runtime_frame()
    if not font_ready and not font_queued then
        font_queued = true
        pcall(tempest.queue, load_font)
    end
    local now = os.clock()
    if now - last_poll >= 0.12 then
        last_poll = now
        pcall(parse_snapshot)
        pcall(build_online_friends, now)
        rebuild_whisper_candidates()
    end

    -- 常驻 on_draw 已让 1.1.3+/1.1.4 每帧构建 ImGui 帧并喂鼠标消息；
    -- 这里 capture 只在状态切换时调用一次。
    local captured = state_visible and state_active
    if captured ~= capture_ours then
        pcall(ui.capture, captured)
        capture_ours = captured
    end
    -- 1.1.4 不转鼠标按键：绘制前用系统按键状态补全 ImGuiIO（帧内边沿量必须此时设）。
    pcall(inject_mouse_buttons)
    local ok, err = pcall(draw)
    if not ok then log("draw error: %s", tostring(err)) end

    -- 1.1.4 交互诊断：对照系统左键与 ImGui 左键，统计 2 秒内按下帧数/次数。
    -- 只读 igIsMouseDown，不调用 igIsMouseClicked，避免消费点击边沿影响真实按钮。
    if state_active and capture_ours then
        local okSys, sysDown = false, false
        if user32_ok then
            okSys, sysDown = pcall(function()
                return band(user32.GetAsyncKeyState(0x01), 0x8000) ~= 0
            end)
        end
        if okSys and sysDown then
            diag_sys_down = diag_sys_down + 1
            if not diag_sys_was_down then diag_sys_press = diag_sys_press + 1 end
        end
        diag_sys_was_down = okSys and sysDown or false

        -- 采集系统层回车：区分"回车没到系统"vs"到了但 C 端没发送"
        if user32_ok then
            local oke, eDown = pcall(function()
                return band(user32.GetAsyncKeyState(0x0D), 0x8000) ~= 0
                    or band(user32.GetAsyncKeyState(0x0A), 0x8000) ~= 0  -- 主键盘/小键盘 Enter
            end)
            if oke and eDown and not diag_enter_was_down then
                diag_enter = diag_enter + 1
            end
            diag_enter_was_down = oke and eDown or false
        end

        local okd, down = pcall(C.igIsMouseDown, 0)
        if okd and down then
            diag_down = diag_down + 1
            if not diag_was_down then diag_press = diag_press + 1 end
        end
        diag_was_down = okd and down or false
        local nowd = os.clock()
        if nowd >= diag_next then
            if diag_next ~= 0 then
                local okw, mw, kb, tx = pcall(ui.want)
                local mws, kbs, txs = "?", "?", "?"
                if okw then mws, kbs, txs = tostring(mw), tostring(kb), tostring(tx) end
                local okm, mx, my = pcall(ui.mouse)
                local okst, stats = pcall(ui.stats)
                log("diag: want=%s/%s/%s mouse=%s,%s sysDown=%d sysPress=%d imgDown=%d imgPress=%d tabClicks=%d enter=%d inject=%s/%s built=%s",
                    mws, kbs, txs,
                    tostring(okm and mx or "?"), tostring(okm and my or "?"),
                    diag_sys_down, diag_sys_press,
                    diag_down, diag_press, diag_tab_clicks, diag_enter,
                    tostring(inject_ok), (inject_err ~= "" and inject_err or "-"),
                    tostring(okst and stats and stats.built or "?"))
            end
            diag_next = nowd + 2
            diag_down, diag_press = 0, 0
            diag_sys_down, diag_sys_press = 0, 0
            diag_tab_clicks = 0
            diag_enter = 0
        end
    else
        diag_next, diag_down, diag_press, diag_was_down = 0, 0, 0, false
        diag_sys_down, diag_sys_press, diag_sys_was_down = 0, 0, false
        diag_tab_clicks = 0
        diag_enter, diag_enter_was_down = 0, false
    end
end

-- 常驻注册，整个 mod 生命周期内不 ui.off_draw：让 1.1.3+/1.1.4 始终构建 ImGui 帧并喂鼠标消息。
ui.on_draw(draw_runtime_frame)

log("loaded; key=%s (native-edit overlay mode)", tostring(cfg.key))
pcall(function()
    if type(memory) == "table" and type(memory.scan) == "function" then
        init_friend_reader(os.clock() + 1)
    else
        log("friend reader unavailable: memory API missing")
    end
end)
