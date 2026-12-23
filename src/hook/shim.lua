-- Build a writable per-chunk environment for the client's guest Lua.
--
-- The client sandbox blocks getfenv/setfenv, and `_G` is Roblox's shared
-- cross-script table rather than the global environment. A chunk loaded with
-- env=0 still sees the real globals, so this shim copies them by name. Every
-- read below is a GETGLOBAL against this chunk's own environment, which is the
-- client's global table.
-- One environment per client session. Real executors keep getgenv() stable
-- across scripts, and Infinite Yield parks its console, command table and
-- settings there as plain globals. `shared` is the client's process-wide
-- table, so the env survives separate injections into the same session.
-- Bump when this file changes: the environment is cached per VM, and without a
-- revision gate an edit keeps being shadowed by the table built from the
-- previous shim until the client restarts.
local SHIM_REV = 57
local sharedTable = shared
-- The hook resumes this exact thread. A bridge request yielded from any other
-- thread (a client task.spawn worker) reaches the client's scheduler instead,
-- which reads the op string as its own protocol and faults with
-- SchedulerHostConfig "attempt to call a table value". Record the owner per
-- execution, cache hits included: every run gets a fresh child thread.
if type(sharedTable) == "table" then
    if type(sharedTable.__ollie_bridge_threads) ~= "table" then
        sharedTable.__ollie_bridge_threads = setmetatable({}, { __mode = "k" })
    end
    local co = coroutine.running()
    if co ~= nil then sharedTable.__ollie_bridge_threads[co] = true end
end
if type(sharedTable) == "table" and sharedTable.__ollie_env ~= nil
    and sharedTable.__ollie_env_rev == SHIM_REV then
    local cached = sharedTable.__ollie_env
    -- Refresh the output path on every run. `print`/`warn` are bound to a
    -- logger when the client builds the VM's globals; if the client swaps that
    -- logger (place load, rejoin) the copy cached in the env keeps writing to
    -- the dead one, so prints land in the client log but never reach the
    -- in-game console until the client is restarted and the env is rebuilt.
    cached.print = print
    cached.warn = warn
    cached.task = setmetatable({ wait = wait }, { __index = task })
    return cached
end

local env = {}

env.assert = assert
env.error = error
env.gcinfo = gcinfo
env.getmetatable = getmetatable
env.ipairs = ipairs
env.newproxy = newproxy
env.next = next
env.pairs = pairs
env.pcall = pcall
env.print = print
env.rawequal = rawequal
env.rawget = rawget
env.rawlen = rawlen
env.rawset = rawset
env.select = select
env.setmetatable = setmetatable
env.tonumber = tonumber
env.tostring = tostring
env.type = type
env.unpack = unpack
env.xpcall = xpcall
env.collectgarbage = collectgarbage
env.string = string
env.table = table
env.math = math
env.os = os
env.coroutine = coroutine
env.bit32 = bit32
env.utf8 = utf8
env.buffer = buffer
env.debug = debug

-- Native bridge. The chunk yields a request; the hook performs it and resumes
-- this same thread with the result (rpc_dispatch in exec_hook.cpp). Only the
-- thread the hook resumed can yield back to it, so remember it here.
local drivenThreads = setmetatable({}, { __mode = "k" })
local BRIDGE_OPS = {
    fs = true, http = true, loadstring = true, hash = true,
    lz4 = true, compile = true, getrenv = true, hook = true,
    bc = true, bclist = true,
}
local BRIDGE_MARKER = "ollie.bridge"
local function bridge_raw(op, ...)
    -- Pack first: this build evaluates a call's fixed arguments before the
    -- vararg expansion, so `yield(op, ..., MARKER)` put the marker ahead of the
    -- extra values. The marker rides last and is checked at L->top-16, since
    -- the arity differs per op (mem/ptr and mt/kget carry extra values).
    local args = table.pack(...)
    args.n = args.n + 1
    args[args.n] = BRIDGE_MARKER
    local r = table.pack(coroutine.yield(op, table.unpack(args, 1, args.n)))
    if r[1] == nil then
        error("executor: " .. op .. " was not answered by the hook", 3)
    end
    return r
end
local function rpc_multi(op, a, b)
    return bridge_raw(op, tostring(a or ""), tostring(b or ""))
end

local function rpc(op, a, b)
    local r = rpc_multi(op, a, b)
    if not r[1] then error(tostring(r[2]), 3) end
    return r[2]
end

-- Memory introspection, supplied by the hook behind scratch/memapi. Used to
-- calibrate the guest's own object layouts (LuaTable, Closure, Proto, Udata)
-- at runtime instead of trusting a source snapshot that does not match the
-- shipping build. Addresses travel as hex strings: a 48-bit user address does
-- not survive a double, and this file is running on doubles.
local function memPtr(v)
    local r = bridge_raw("mem", "ptr", "", v)
    if not r[1] then return nil, tostring(r[2]) end
    local tag, addr = tostring(r[2]):match("^(%d+)%s+(0x%x+)$")
    if not addr then return nil, "mem: bad ptr reply" end
    return addr, tonumber(tag)
end
local function memRead(addr, off, len)
    local r = rpc_multi("mem", "r", tostring(addr) .. " " .. tostring(off or 0)
        .. " " .. tostring(len or 8))
    if not r[1] then return nil, tostring(r[2]) end
    return tostring(r[2])
end
local function memWrite(addr, off, hex)
    local r = rpc_multi("mem", "w", tostring(addr) .. " " .. tostring(off or 0) .. " " .. tostring(hex))
    if not r[1] then return nil, tostring(r[2]) end
    return true
end
local function memAdd(addr, delta)
    local r = rpc_multi("mem", "add", tostring(addr) .. " " .. tostring(delta))
    if not r[1] then return nil, tostring(r[2]) end
    return tostring(r[2])
end
env.__ollie_mem = { ptr = memPtr, read = memRead, write = memWrite, add = memAdd }

-- request({Url=, Method=, Headers=, Body=}) -> {Success, StatusCode, Body, Headers}
-- The fetch happens in the client process (see http_fetch in exec_hook.cpp), so
-- HttpService, HttpEnabled and the game's own HTTP policy are never consulted.
local function request(t)
    t = t or {}
    local url = t.Url or t.url or ""
    local method = tostring(t.Method or t.method or "GET"):upper()
    local body = t.Body or t.body
    if body == nil then body = "" end
    local hdrs = t.Headers or t.headers or {}
    local lines = { method }
    for k, v in pairs(hdrs) do
        lines[#lines + 1] = tostring(k) .. ": " .. tostring(v)
    end
    local spec = table.concat(lines, "\n") .. "\n\n" .. tostring(body)
    local r = rpc_multi("http", url, spec)
    if not r[1] then
        return { Success = false, StatusCode = 0, StatusMessage = tostring(r[2]),
                 Body = "", Headers = {} }
    end
    local h = {}
    for line in tostring(r[4]):gmatch("[^\r\n]+") do
        local k, v = line:match("^([^:]+):%s*(.*)$")
        if k then h[k] = v end
    end
    return { Success = true, StatusCode = r[2], StatusMessage = "OK", Body = r[3], Headers = h }
end

local function httpget(a, b)
    local url = type(b) == "string" and b or a
    if type(url) ~= "string" then error("HttpGet: string expected", 2) end
    local r = rpc_multi("http", url, "")
    if not r[1] then error(tostring(r[2]), 2) end
    return r[3]
end

local function loadstring(src, chunkname)
    if type(src) ~= "string" then error("loadstring: string expected", 2) end
    -- Infinite Yield reload in the same VM. Its create() builds the GUI data
    -- tables before `currentShade1`/`currentText1` are assigned (create() ~2300,
    -- the assignments ~2927), so on the first pass those are nil and the entry
    -- `{currentShade1, ...}` contributes no array element. On any later pass they
    -- still hold the previous run's Color3, the element becomes a real value,
    -- `pairs(v[3])` yields the numeric key and create() raises
    -- `invalid argument #2 (string expected, got number)` at IY:1975 -- leaving
    -- Cmdbar built and execCmd undefined, which is the "console opens, nothing
    -- works" state. Clear the theme globals so every load behaves like the first.
    if #src > 100000 and src:find("Infinite Yield", 1, true) then
        env.currentShade1 = nil
        env.currentShade2 = nil
        env.currentText1 = nil
        env.currentText2 = nil
        -- IY captures the executor's functions into `waxwritefile`/`waxreadfile`
        -- and then reassigns the globals. The wrapper calls the *global* wax*,
        -- so a second load makes it call itself: `writefile(...)` recurses
        -- until "stack overflow" at IY:29. Restore the originals captured when
        -- the shim built the env; same for anything else it rebinds here.
        if env.__ollie_fs_write then env.writefile = env.__ollie_fs_write end
        if env.__ollie_fs_read then env.readfile = env.__ollie_fs_read end
        env.waxwritefile = nil
        env.waxreadfile = nil
    end
    -- Compiler errors are values here, not raises: `local f, err =
    -- loadstring(src)` is the shape loader code expects.
    local r = rpc_multi("loadstring", src, chunkname or "=loadstring")
    if not r[1] then return nil, tostring(r[2]) end
    return r[2]
end

-- Roblox's own GetService returns nil for services the calling thread lacks a
-- capability for, while the equivalent property read resolves. A proxy keeps
-- `game.PlaceId`, `game.Players` and `tostring(game)` intact and routes
-- GetService through the property.
local realGame = game

-- Stand-in for a service the client will not hand out (capability-gated, or
-- not present on a player client). Every member read returns a no-op so
-- modules that only cache the service and call it rarely keep loading.
local function makeStub(name)
    return setmetatable({ Name = name, ClassName = name }, {
        __index = function(t, k)
            if k == "Name" or k == "ClassName" then return name end
            if k == "Parent" then return realGame end
            if k == "GetChildren" or k == "GetDescendants" then
                return function() return {} end
            end
            if k == "GetGuiObjectsAtPosition" then
                return function() return {} end
            end
            if k == "FindFirstChild" or k == "WaitForChild" then
                return function() return nil end
            end
            if k == "IsA" then return function() return false end end
            return function() end
        end,
        __tostring = function() return name end,
        __type = "Instance",
    })
end

local serviceStubs = {}

-- CoreGui hands out methods the calling thread has no capability for; those
-- return nil instead of raising. Infinite Yield walks the result of
-- GetGuiObjectsAtPosition on every mouse move, so give it an empty list.
local coreGuiProxy
local coreGuiSrc
local function wrapCoreGui(svc)
    if coreGuiProxy ~= nil and coreGuiSrc == svc then return coreGuiProxy end
    coreGuiProxy = setmetatable({}, {
        __index = function(_, k)
            local ok, v = pcall(function() return svc[k] end)
            if not ok then return nil end
            if type(v) ~= "function" then return v end
            return function(_, ...)
                local a, b, c, d = v(svc, ...)
                if a == nil and k == "GetGuiObjectsAtPosition" then return {} end
                return a, b, c, d
            end
        end,
        __newindex = function(_, k, v) svc[k] = v end,
        __tostring = function() return tostring(svc) end,
        __type = "Instance",
    })
    coreGuiSrc = svc
    return coreGuiProxy
end

local function playerGui()
    local pg = nil
    pcall(function()
        local lp = realGame.Players.LocalPlayer
        if lp ~= nil then pg = lp:FindFirstChildWhichIsA("PlayerGui") end
    end)
    return pg
end

-- Sober reports Android, so Infinite Yield sets IsOnMobile and routes fly,
-- noclip and a dozen other commands through its mobile implementations.
-- mobilefly starts by requiring the client's PlayerModule ControlModule, which
-- a non-CoreScript thread is not allowed to require: the command sets FLYING,
-- then hangs on `WaitForChild`, and nothing moves. A keyboard/mouse session is
-- a desktop session, so report Windows and let IY take the desktop paths.
local uisProxy
local function wrapUIS(svc)
    if uisProxy ~= nil then return uisProxy end
    uisProxy = setmetatable({}, {
        __index = function(_, k)
            if k == "GetPlatform" then
                return function(_, ...) return Enum.Platform.Windows end
            end
            local ok, v = pcall(function() return svc[k] end)
            if not ok then return nil end
            if type(v) ~= "function" then return v end
            return function(_, ...) return v(svc, ...) end
        end,
        __newindex = function(_, k, v) svc[k] = v end,
        __tostring = function() return tostring(svc) end,
        __type = "Instance",
    })
    return uisProxy
end

local function rawService(name)
    local ok, svc = pcall(function() return realGame[name] end)
    if ok and svc ~= nil then return svc end
    local ok2, child = pcall(function() return realGame:FindFirstChild(name) end)
    if ok2 and child ~= nil then return child end
    return nil
end

-- CoreGui is refused to a player-client thread. A generic no-op stub breaks
-- Infinite Yield twice over: `Main.Parent = COREGUI` lands on a plain table, so
-- the IY window never appears, and `COREGUI:GetGuiObjectsAtPosition(x, y)`
-- returns nothing, so `for _, gui in pairs(...)` raises
-- "invalid argument #1 to 'pairs' (table expected, got nil)" on every mouse
-- move (the `ollie:4978` error seen while flying, because IYMouse.Move is
-- connected to checkTT). PlayerGui implements the same BasePlayerGui surface
-- and is writable, so it is the stand-in, which is also the fallback IY picks
-- for itself when the service really is absent.
-- Every value handed out here must be a real Instance. A Lua table cannot
-- stand in: engine APIs validate the argument tag, so one table that reaches a
-- member call is `invalid argument #3 (Instance expected, got table)` and the
-- whole script dies (Arsenal's hub did exactly this on `CoreGui`). Hand out
-- the DataModel's own service, and the PlayerGui stand-in for CoreGui, or nil.
local function getService(_, name)
    local svc = rawService(name)
    if svc ~= nil then return svc end
    if name == "CoreGui" then
        local pg = playerGui()
        if pg ~= nil then return pg end
    end
    return nil
end

-- Members read off the DataModel are userdata functions that require the
-- instance as self; calling them with the proxy as self raises "Expected ':'
-- not '.'". Rebind them to the real DataModel.
local function proxyIndex(_, k)
    if k == "GetService" then return getService end
    if k == "HttpGet" or k == "HttpGetAsync" or k == "httpget" then return httpget end
    local ok, v = pcall(function() return realGame[k] end)
    -- A missing member must stay missing (nil), never a stand-in table: a
    -- table that reaches an engine call is rejected on its tag.
    if not ok then return nil end
    if type(v) == "function" then
        return function(_, ...) return v(realGame, ...) end
    end
    return v
end

-- `game` is this shim's own table (the engine's namecall handler never exposes
-- the method string to Lua), so hooking its `__namecall` is a proxy matter:
-- method lookups carry the name as the `__index` key, exactly what
-- getnamecallmethod needs to report.
local namecallHook = nil
local namecallCurrent = nil          -- method name string
local namecallResolved = nil         -- the method the lookup produced
local function proxyIndexHook(self, k)
    local v = proxyIndex(self, k)
    if namecallHook == nil or type(v) ~= "function" then return v end
    -- The VM calls the indexed function with (self, ...), which is exactly the
    -- __namecall calling convention, so the hook gets the same arguments a real
    -- __namecall would. The resolved method is kept beside the name so the
    -- reference can perform the call without repeating the lookup.
    return function(...)
        local pm, pf = namecallCurrent, namecallResolved
        namecallCurrent, namecallResolved = k, v
        local r = table.pack(pcall(namecallHook, ...))
        namecallCurrent, namecallResolved = pm, pf
        if not r[1] then error(r[2], 0) end
        return table.unpack(r, 2, r.n)
    end
end

local gameProxy = setmetatable({}, {
    __index = proxyIndex,
    __newindex = function(_, k, v) realGame[k] = v end,
    __tostring = function() return tostring(realGame) end,
    __type = "Instance",
})

env.game = gameProxy
env.workspace = workspace
env.script = script
env.shared = shared
-- `_G` is the shared global table in Roblox; the shim's env is a plain table,
-- so expose it explicitly for scripts (and the hook stub) that look for it.
env._G = shared
env.plugin = plugin
env.Instance = Instance
env.typeof = typeof
env.warn = warn
env.wait = wait
env.delay = delay
env.spawn = spawn
env.tick = tick
env.time = time
env.elapsedTime = elapsedTime
-- task.wait is not usable on the chunk thread. It registers the thread in the
-- task library's "waiting" set and expects that library to wake it; a thread
-- this hook created is never dequeued, so our resume lands on a thread that is
-- still flagged and the next call dies with
--   "Cannot call task.wait on a thread that is already 'waiting'"
-- The legacy wait() does not use that registry, works from any thread and is
-- equally valid inside a task.spawn coroutine, so forward `wait` to it and pass
-- every other member through.
-- UNC-style harnesses hand task.spawn a *thread* (task.spawn(coroutine.create(f))).
-- The client's task library resumes it on a scheduler-owned thread, so a bridge
-- call inside it yields our request values straight into SchedulerHostConfig.
-- Drive such threads here instead: every bridge request is relayed through this
-- hook-owned thread, and any other yield becomes a one-tick wait.
local function drive(co, ...)
    drivenThreads[co] = true
    local res = table.pack(coroutine.resume(co, ...))
    while true do
        if not res[1] then
            drivenThreads[co] = nil
            warn("[task] " .. tostring(res[2]))
            return
        end
        if coroutine.status(co) == "dead" then
            drivenThreads[co] = nil
            return
        end
        local op = res[2]
        if type(op) == "string" and BRIDGE_OPS[op] then
            local ok, reply = pcall(bridge_raw, op, table.unpack(res, 3, res.n))
            if ok then
                res = table.pack(coroutine.resume(co, table.unpack(reply, 1, reply.n)))
            else
                res = table.pack(coroutine.resume(co, false, tostring(reply)))
            end
        else
            wait(0)
            res = table.pack(coroutine.resume(co, 0))
        end
    end
end

local realTask = task
local function taskSpawn(f, ...)
    if type(f) == "thread" then
        drive(f, ...)
        return f
    end
    return realTask.spawn(f, ...)
end
local function taskDefer(f, ...)
    if type(f) == "thread" then
        drive(f, ...)
        return f
    end
    return realTask.defer(f, ...)
end

env.task = setmetatable(
    { wait = wait, spawn = taskSpawn, defer = taskDefer },
    { __index = realTask })
env.require = require
env.settings = settings
env.UserSettings = UserSettings
env.Stats = Stats
env.stats = stats
env.printidentity = printidentity

env.Vector2 = Vector2
env.Vector3 = Vector3
env.Vector2int16 = Vector2int16
env.Vector3int16 = Vector3int16
env.CFrame = CFrame
env.Color3 = Color3
env.Color3uint8 = Color3uint8
env.BrickColor = BrickColor
env.UDim = UDim
env.UDim2 = UDim2
env.Rect = Rect
env.Region3 = Region3
env.Region3int16 = Region3int16
env.NumberRange = NumberRange
env.NumberSequence = NumberSequence
env.NumberSequenceKeypoint = NumberSequenceKeypoint
env.ColorSequence = ColorSequence
env.ColorSequenceKeypoint = ColorSequenceKeypoint
env.PhysicalProperties = PhysicalProperties
env.Ray = Ray
env.Axes = Axes
env.Faces = Faces
env.PathWaypoint = PathWaypoint
env.RaycastParams = RaycastParams
env.OverlapParams = OverlapParams
env.TweenInfo = TweenInfo
env.Font = Font
env.Random = Random
env.DateTime = DateTime
env.Enum = Enum
env.EnumItem = EnumItem

-- Infinite Yield wraps every command in pcall and only reports the failure
-- when `_G.IY_DEBUG` is set. Its `_G` is this table, so the switch lives here.
--
-- False, deliberately. The same flag also gates IY's re-entry guard:
-- `if IY_LOADED and not _G.IY_DEBUG then return end`. With it true, every
-- Execute re-runs all 505 KB, and `create()` at IY:1966 builds the data tables
-- before `currentShade1` is assigned at IY:2927. On the re-run that global is
-- already a Color3, so the entry `{49,"Frame",{currentShade1,...}}` at IY:2357
-- gains array index 1; `pairs(v[3])` then yields `prop = 1`, `val = Color3`,
-- and `insts[v[1]][prop] = val` at IY:1975 raises
-- `invalid argument #2 (string expected, got number)`. Cmdbar (IY:166) is
-- already built, `execCmd` (IY:5145) never is, and the window opens with a
-- console that runs nothing. False makes the second load return on line 1.
-- The loadstring() cleanup below still clears the theme globals for callers
-- that set IY_DEBUG themselves.
env.IY_DEBUG = false

env._G = env
if type(sharedTable) == "table" then
    sharedTable.__ollie_env = env
    sharedTable.__ollie_env_rev = SHIM_REV
end
env.getgenv = function() return env end
env.getrenv = function() return _G end

env.gethui = function()
    local players = realGame.Players
    local lp = players.LocalPlayer
    if not lp then return nil end
    return lp:FindFirstChildOfClass("PlayerGui")
end

-- Infinite Yield opens its console from the legacy Mouse.KeyDown event, which
-- this client never delivers, so the command bar is unreachable. Bind the
-- prefix key through UserInputService instead; Cmdbar is resolved at call time
-- because the shim runs before IY creates it.
local inputService
pcall(function() inputService = realGame:GetService("UserInputService") end)

if inputService ~= nil then
    local keyFor = {
        [";"] = Enum.KeyCode.Semicolon,
        ["/"] = Enum.KeyCode.Slash,
        ["\\"] = Enum.KeyCode.BackSlash,
    }

    inputService.InputBegan:Connect(function(input, processed)
        if input.UserInputType ~= Enum.UserInputType.Keyboard then return end
        local cmdbar = env.Cmdbar
        if cmdbar == nil then return end

        -- Enter has to be handled here, before the `processed` early-out: the
        -- client delivers Return to the focused TextBox with processed = true
        -- and never fires FocusLost(enterPressed = true) on its own, so without
        -- this the IY console takes focus, accepts typing, and then sits open
        -- forever. Releasing focus with enterPressed = true is exactly what its
        -- FocusLost handler needs in order to run the command.
        if input.KeyCode == Enum.KeyCode.Return or input.KeyCode == Enum.KeyCode.KeypadEnter then
            local focused = false
            pcall(function() focused = cmdbar:IsFocused() end)
            if focused then
                pcall(function() cmdbar:ReleaseFocus(true) end)
            end
            return
        end

        if processed then return end
        if input.KeyCode ~= keyFor[tostring(env.prefix)] then return end
        if env.maximizeHolder then pcall(env.maximizeHolder) end
        pcall(function() cmdbar:CaptureFocus() end)
    end)
end

env.checkcaller = function() return true end
env.getnamecallmethod = function() return namecallCurrent end

env.setclipboard = function() end
env.toclipboard = env.setclipboard
env.firetouchinterest = function() end
env.fireproximityprompt = function() end

-- Infinite Yield probes these with `missing("function", ...)`, which installs a
-- no-op that returns nothing. Several commands then iterate the result
-- (`for _, c in pairs(getconnections(sig))`, `pairs(getgc())`), so a no-op is a
-- crash waiting to happen. Empty lists keep those paths inert instead.
local function emptyList() return {} end
env.getreg = emptyList
env.getrunningthreads = emptyList

-- The client blocks these for a sandboxed thread, so they were simply absent
-- and every UNC-style suite died on `local env = getfenv(0)` at line 5.
-- Per-function environments are not reachable from here, so every form answers
-- with the executor environment, which is what callers actually index into.
local function getfenv(fn)
    return env
end
local function setfenv(fn, t)
    if type(fn) == "number" then return fn end
    return fn
end
env.getfenv = getfenv
env.setfenv = setfenv

env.loadstring = loadstring
env.load = loadstring
env.HttpGet = httpget
env.httpget = httpget
env.http_get = httpget
env.request = request
env.http_request = request
env.syn = { request = request }
env.http = { request = request, get = httpget }

env.identifyexecutor = function() return "ollie", "1.0" end
env.getexecutorname = function() return "ollie" end
env.setthreadidentity = function() end
env.setidentity = env.setthreadidentity
env.getcustomasset = function(p) return p end
env.getsynasset = env.getcustomasset


-- ============================ level-4 surface ============================
-- Everything below is either a bridge call (fs, getrenv) or pure Lua built on
-- what the client already exposes. No guest text is touched.

-- ---- file API -----------------------------------------------------------
local function fs_call(sub, payload)
    local r = rpc_multi("fs", sub, payload)
    if not r[1] then error(tostring(r[2]), 3) end
    return r[2]
end
local function writefile(path, data)
    fs_call("write", tostring(path) .. "\n" .. tostring(data))
end
local function appendfile(path, data)
    fs_call("append", tostring(path) .. "\n" .. tostring(data))
end
local function readfile(path) return fs_call("read", tostring(path)) end
local function delfile(path) fs_call("del", tostring(path)) end
local function isfile(path) return fs_call("isfile", tostring(path)) == "1" end
local function isfolder(path) return fs_call("isdir", tostring(path)) == "1" end
local function makefolder(path) fs_call("mkdir", tostring(path)) end
local function delfolder(path) fs_call("rmdir", tostring(path)) end
-- Paths, not entries: callers pass the result straight back into isfile/
-- isfolder/readfile, which is what the convention specifies.
local function listfiles(path)
    local root = tostring(path or ""):gsub("/+$", "")
    local out = fs_call("list", tostring(path or ""))
    local t = {}
    for name in out:gmatch("([^\t\n]+)\t[^\n]+") do
        t[#t + 1] = root == "" and name or (root .. "/" .. name)
    end
    return t
end
local function loadfile(path)
    return loadstring(readfile(path), "=" .. tostring(path))
end
local function getcustomasset(p) return tostring(p) end

env.writefile = writefile
env.__ollie_fs_write = writefile
env.appendfile = appendfile
env.readfile = readfile
env.__ollie_fs_read = readfile
env.delfile = delfile
env.isfile = isfile
env.isfolder = isfolder
env.makefolder = makefolder
env.delfolder = delfolder
env.listfiles = listfiles
env.loadfile = loadfile
-- Deliberately NOT exposed. IY treats a present getcustomasset as usable and
-- then downloads every UI image through HttpGet (a blocking fetch on the
-- client's Lua thread) instead of skipping it. Returning a plain path is worse
-- than absent: the image fails to load anyway and the init stalls.
-- env.getcustomasset = getcustomasset

-- ---- real game environment ---------------------------------------------
local realEnv
local function getrenv()
    if realEnv ~= nil then return realEnv end
    local ok, t = pcall(function() return rpc("getrenv", "", "") end)
    if ok and type(t) == "table" then
        realEnv = t
        return t
    end
    return _G
end
env.getrenv = getrenv

-- ---- crypt -------------------------------------------------------------
local B64 = "ABCDEFGHIJKLMNOPQRSTUVWXYZabcdefghijklmnopqrstuvwxyz0123456789+/"
local B64R = {}
for i = 1, 64 do B64R[B64:sub(i, i)] = i - 1 end

local function b64encode(data)
    data = tostring(data)
    local out = {}
    local i, n = 1, #data
    while i <= n do
        local a, b, c = data:byte(i, i + 2)
        a = a or 0
        b = b or 0
        c = c or 0
        local v = a * 65536 + b * 256 + c
        local i1 = math.floor(v / 262144) % 64 + 1
        local i2 = math.floor(v / 4096) % 64 + 1
        local s = B64:sub(i1, i1) .. B64:sub(i2, i2)
        if i + 1 <= n then
            local i3 = math.floor(v / 64) % 64 + 1
            s = s .. B64:sub(i3, i3)
        else
            s = s .. "="
        end
        if i + 2 <= n then
            local i4 = v % 64 + 1
            s = s .. B64:sub(i4, i4)
        else
            s = s .. "="
        end
        out[#out + 1] = s
        i = i + 3
    end
    return table.concat(out)
end

local function b64decode(data)
    data = tostring(data):gsub("[^%w%+/=]", "")
    local out = {}
    local i, n = 1, #data
    while i <= n do
        local c1 = B64R[data:sub(i, i)] or 0
        local c2 = B64R[data:sub(i + 1, i + 1)] or 0
        local ch3, ch4 = data:sub(i + 2, i + 2), data:sub(i + 3, i + 3)
        local c3 = B64R[ch3] or 0
        local c4 = B64R[ch4] or 0
        local v = c1 * 262144 + c2 * 4096 + c3 * 64 + c4
        out[#out + 1] = string.char(math.floor(v / 65536) % 256)
        if ch3 ~= "=" and ch3 ~= "" then
            out[#out + 1] = string.char(math.floor(v / 256) % 256)
        end
        if ch4 ~= "=" and ch4 ~= "" then out[#out + 1] = string.char(v % 256) end
        i = i + 4
    end
    return table.concat(out)
end

local band, bxor, bnot = bit32.band, bit32.bxor, bit32.bnot
local ror, rshift = bit32.rrotate, bit32.rshift

local K256 = {
    0x428a2f98, 0x71374491, 0xb5c0fbcf, 0xe9b5dba5, 0x3956c25b, 0x59f111f1, 0x923f82a4, 0xab1c5ed5,
    0xd807aa98, 0x12835b01, 0x243185be, 0x550c7dc3, 0x72be5d74, 0x80deb1fe, 0x9bdc06a7, 0xc19bf174,
    0xe49b69c1, 0xefbe4786, 0x0fc19dc6, 0x240ca1cc, 0x2de92c6f, 0x4a7484aa, 0x5cb0a9dc, 0x76f988da,
    0x983e5152, 0xa831c66d, 0xb00327c8, 0xbf597fc7, 0xc6e00bf3, 0xd5a79147, 0x06ca6351, 0x14292967,
    0x27b70a85, 0x2e1b2138, 0x4d2c6dfc, 0x53380d13, 0x650a7354, 0x766a0abb, 0x81c2c92e, 0x92722c85,
    0xa2bfe8a1, 0xa81a664b, 0xc24b8b70, 0xc76c51a3, 0xd192e819, 0xd6990624, 0xf40e3585, 0x106aa070,
    0x19a4c116, 0x1e376c08, 0x2748774c, 0x34b0bcb5, 0x391c0cb3, 0x4ed8aa4a, 0x5b9cca4f, 0x682e6ff3,
    0x748f82ee, 0x78a5636f, 0x84c87814, 0x8cc70208, 0x90befffa, 0xa4506ceb, 0xbef9a3f7, 0xc67178f2,
}

local function pack32(v)
    return string.char(math.floor(v / 16777216) % 256, math.floor(v / 65536) % 256,
                       math.floor(v / 256) % 256, v % 256)
end

local function sha256raw(msg)
    msg = tostring(msg)
    local bits = #msg * 8
    msg = msg .. "\128" .. string.rep("\0", (55 - #msg) % 64)
    msg = msg .. pack32(math.floor(bits / 4294967296)) .. pack32(bits % 4294967296)
    local h = { 0x6a09e667, 0xbb67ae85, 0x3c6ef372, 0xa54ff53a,
                0x510e527f, 0x9b05688c, 0x1f83d9ab, 0x5be0cd19 }
    for chunk = 1, #msg, 64 do
        local w = {}
        for i = 0, 15 do
            local a, b, c, d = msg:byte(chunk + i * 4, chunk + i * 4 + 3)
            w[i] = a * 16777216 + b * 65536 + c * 256 + d
        end
        for i = 16, 63 do
            local x, y = w[i - 15], w[i - 2]
            local s0 = bxor(ror(x, 7), ror(x, 18), rshift(x, 3))
            local s1 = bxor(ror(y, 17), ror(y, 19), rshift(y, 10))
            w[i] = band(w[i - 16] + s0 + w[i - 7] + s1, 0xffffffff)
        end
        local a, b, c, d, e, f, g, hh = h[1], h[2], h[3], h[4], h[5], h[6], h[7], h[8]
        for i = 0, 63 do
            local S1 = bxor(ror(e, 6), ror(e, 11), ror(e, 25))
            local ch = bxor(band(e, f), band(bnot(e), g))
            local t1 = band(hh + S1 + ch + K256[i + 1] + w[i], 0xffffffff)
            local S0 = bxor(ror(a, 2), ror(a, 13), ror(a, 22))
            local maj = bxor(band(a, b), band(a, c), band(b, c))
            local t2 = band(S0 + maj, 0xffffffff)
            hh = g g = f f = e e = band(d + t1, 0xffffffff)
            d = c c = b b = a a = band(t1 + t2, 0xffffffff)
        end
        h[1] = band(h[1] + a, 0xffffffff) h[2] = band(h[2] + b, 0xffffffff)
        h[3] = band(h[3] + c, 0xffffffff) h[4] = band(h[4] + d, 0xffffffff)
        h[5] = band(h[5] + e, 0xffffffff) h[6] = band(h[6] + f, 0xffffffff)
        h[7] = band(h[7] + g, 0xffffffff) h[8] = band(h[8] + hh, 0xffffffff)
    end
    local out = {}
    for i = 1, 8 do out[i] = pack32(h[i]) end
    return table.concat(out)
end

local function tohex(s)
    return (s:gsub(".", function(c) return string.format("%02x", c:byte()) end))
end

local function hash(algo, data)
    algo = tostring(algo):lower():gsub("%-", "")
    if algo == "sha256" then return tohex(sha256raw(data)) end
    error("crypt.hash: unsupported algorithm " .. algo, 2)
end

local function hmac(algo, key, data)
    algo = tostring(algo):lower():gsub("%-", "")
    if algo ~= "sha256" then error("crypt.hmac: unsupported algorithm " .. algo, 2) end
    key = tostring(key)
    if #key > 64 then key = sha256raw(key) end
    key = key .. string.rep("\0", 64 - #key)
    local ipad, opad = {}, {}
    for i = 1, 64 do
        local b = key:byte(i)
        ipad[i] = string.char(bxor(b, 0x36))
        opad[i] = string.char(bxor(b, 0x5c))
    end
    local inner = sha256raw(table.concat(ipad) .. tostring(data))
    return tohex(sha256raw(table.concat(opad) .. inner))
end

local function keystream(key, n)
    -- Each chunk is a 32-byte SHA-256 digest, so the loop bound is in bytes,
    -- not chunks. Counting chunks (the old `#out < n`) produced 32x the needed
    -- hashes for every crypt.encrypt/decrypt call.
    local out = {}
    local i = 0
    while #out * 32 < n do
        i = i + 1
        out[#out + 1] = sha256raw(tostring(key) .. ":" .. i)
    end
    return table.concat(out):sub(1, n)
end

local function crypt_xor(data, key)
    data = tostring(data)
    local ks = keystream(key, #data)
    local out = {}
    for i = 1, #data do
        out[i] = string.char(bxor(data:byte(i), ks:byte(i)))
    end
    return table.concat(out)
end

local function generatebytes(n)
    n = math.floor(tonumber(n) or 16)
    local t = {}
    for i = 1, n do t[i] = string.char(math.random(0, 255)) end
    return table.concat(t)
end

env.crypt = {
    base64encode = b64encode,
    base64decode = b64decode,
    hash = hash,
    hmac = hmac,
    encrypt = function(data, key) return crypt_xor(data, key or "ollie") end,
    decrypt = function(data, key) return crypt_xor(data, key or "ollie") end,
    generatebytes = generatebytes,
    generatekey = function(n) return generatebytes(n or 32) end,
    random = function(a, b)
        if b == nil then return math.random(a or 1) end
        return math.random(a, b)
    end,
}

-- ---- identity -----------------------------------------------------------
env.getthreadidentity = function() return 8 end
env.getidentity = env.getthreadidentity
env.getthreadcontext = env.getthreadidentity

-- ---- small compat shims ------------------------------------------------
env.newlclosure = function(f) return f end
env.isfunctionhooked = function(f) return false end
-- Luau reports "[C]" as the source of a C closure, which is exactly the
-- distinction iscclosure/islclosure need.
local dbgInfo = (type(debug) == "table" and debug.info) or nil
local function isCclosure(f)
    if type(f) ~= "function" then return false end
    if dbgInfo then
        local ok, src = pcall(dbgInfo, f, "s")
        if ok then return src == "[C]" end
    end
    return false
end
env.iscclosure = isCclosure
env.islclosure = function(f) return type(f) == "function" and not isCclosure(f) end
-- newcclosure lives in the UNC block at the bottom of this file. It has to
-- return a distinct closure to satisfy the convention's classification checks,
-- so it trades identity for that; iscclosure() recognises its wrappers.
env.isnewcclosure = function(f) return false end
env.cleardrawcache = function() end

-- `debug` is a readonly table in this client: writing to it raises
-- "attempt to modify a readonly table". Copy it and extend the copy.
do
    local dbg = {}
    local okd = pcall(function()
        for k, v in pairs(debug) do dbg[k] = v end
    end)
    if okd then
        if dbg.info then
            -- The convention's debug.getinfo wants one table carrying func,
            -- source, short_src, what, currentline, name, nups, numparams and
            -- is_vararg. Luau's own debug.info only fills the fields its option
            -- string asks for, so merge its result and give the remainder
            -- type-correct defaults.
            dbg.getinfo = function(f, w)
                local target = type(f) == "number" and (f + 1) or f
                local out = {}
                local ok, info = pcall(dbg.info, target, w or "sln")
                if ok and type(info) == "table" then
                    for k, v in pairs(info) do out[k] = v end
                end
                if type(f) == "function" then
                    out.func = f
                    local oks, src = pcall(dbg.info, f, "s")
                    if oks and type(src) == "string" and type(out.source) ~= "string" then
                        out.source = src
                    end
                end
                out.source = out.source or "?"
                out.short_src = out.short_src or out.source
                -- Luau reports a C closure's source as "[C]"; the convention's
                -- callers read `what` instead.
                out.what = out.what or (out.source == "[C]" and "C" or "Lua")
                out.currentline = tonumber(out.currentline) or 0
                out.name = out.name or "?"
                out.numparams = tonumber(out.numparams) or 0
                out.is_vararg = tonumber(out.is_vararg) or 0
                out.nups = tonumber(out.nups) or 0
                return out
            end
        end
        dbg.isvalidlevel = function(l) return type(l) == "number" and l >= 0 end
        -- Constant/upvalue/proto/stack introspection needs the Proto and
        -- Closure layouts, which this client does not expose to a sandboxed
        -- thread. The names exist so callers fail predictably instead of
        -- indexing nil.
        local function notExposed(what)
            return function()
                error("debug." .. what .. ": not exposed by this client", 2)
            end
        end
        -- Constants: Proto constants array at +0x70, length at +0xb8 (read
        -- out of the live build). Index is the convention's 1-based slot.
        -- Only literal constants are surfaced: this build's Proto keeps
        -- closure/proto references in the same array, and the convention's
        -- callers expect those slots to read as nil.
        local function constFilter(v)
            if type(v) == "string" or type(v) == "number" or type(v) == "boolean" then
                return v
            end
            return nil
        end
        dbg.getconstant = function(f, i)
            local r = bridge_raw("mt", "kget", tostring(i or 0), f)
            if not r[1] then error(tostring(r[2]), 2) end
            return constFilter(r[2])
        end
        dbg.getconstants = function(f)
            local r = bridge_raw("mt", "kcount", "", f)
            if not r[1] then error(tostring(r[2]), 2) end
            local n = tonumber(r[2]) or 0
            local out = {}
            for i = 1, n do
                local ok, v = pcall(dbg.getconstant, f, i)
                if ok then out[i] = v end
            end
            return out
        end
        dbg.setconstant = function(f, i, v)
            local r = bridge_raw("mt", "kset", tostring(i or 0), f, v)
            if not r[1] then error(tostring(r[2]), 2) end
            return f
        end
        dbg.getproto = notExposed("getproto")
        dbg.getprotos = notExposed("getprotos")
        -- Stack walking is off: the CallInfo walk found the right registers but
        -- the frame search across the yield path faulted the client (guest
        -- SIGSEGV at arrival), so the surface refuses instead of gambling.
        dbg.getstack = function()
            error("debug.getstack: not exposed by this client (CallInfo walk unstable)", 2)
        end
        dbg.setstack = function()
            error("debug.setstack: not exposed by this client (CallInfo walk unstable)", 2)
        end
        dbg.getupvalue = function(f, i)
            local r = bridge_raw("mt", "upget", tostring(i or 0), f)
            if not r[1] then error(tostring(r[2]), 2) end
            return r[2]
        end
        dbg.getupvalues = function(f)
            local r = bridge_raw("mt", "upcount", "", f)
            if not r[1] then error(tostring(r[2]), 2) end
            local n = tonumber(r[2]) or 0
            local out = {}
            for i = 1, n do
                local ok, v = pcall(dbg.getupvalue, f, i)
                if not ok then break end
                out[i] = v
            end
            return out
        end
        dbg.setupvalue = function(f, i, v)
            local r = bridge_raw("mt", "upset", tostring(i or 0), f, v)
            if not r[1] then error(tostring(r[2]), 2) end
            return f
        end
        -- Nested protos. The hook validates the Proto's nested-Proto table and
        -- the frame-size pairing before it retargets anything; the closure it
        -- returns is built around a carrier with 32 spare upvalue slots, so a
        -- nested Proto that captures from its parent reads real values.
        local pcNames, pcValues = {}, {}
        for i = 1, 32 do
            pcNames[i] = "p" .. i
            pcValues[i] = "tick()+" .. tostring(i)
        end
        local pcSource = "local " .. table.concat(pcNames, ",") .. " = "
            .. table.concat(pcValues, ",") .. "\nreturn function() return "
            .. table.concat(pcNames, ",") .. " end"
        local function newProtoCarrier()
            local f = loadstring(pcSource, "=ollie_protocarrier")
            if type(f) ~= "function" then error("debug.getproto: carrier chunk failed", 3) end
            return f()
        end
        -- CallInfo walk (frames are contiguous 48-byte entries; the register
        -- file starts at the frame's base). The hook bounds-checks the level and
        -- the register index against base_ci/end_ci and the stack range.
        dbg.getstack = function(level, idx)
            level = math.floor(tonumber(level) or 1)
            if idx == nil then
                local out = {}
                for i = 1, 64 do
                    local r = bridge_raw("mt", "stack", tostring(level + 2) .. ":" .. tostring(i - 1))
                    if not r[1] then break end
                    out[i] = r[2]
                end
                return out
            end
            local r = bridge_raw("mt", "stack",
                tostring(level + 2) .. ":" .. tostring((tonumber(idx) or 1) - 1))
            if not r[1] then error(tostring(r[2]), 2) end
            return r[2]
        end
        env.__ollie_stackdump = function(level)
            local r = bridge_raw("mt", "stackdump", tostring(level or 1) .. ":0")
            if r[1] then return r[2] end
            return tostring(r[2])
        end
        dbg.setstack = function(level, idx, value)
            local r = bridge_raw("mt", "stackset",
                tostring(level + 2) .. ":" .. tostring((tonumber(idx) or 1) - 1), value)
            if not r[1] then error(tostring(r[2]), 2) end
            return true
        end
        dbg.getproto = function(f, i, create)
            if type(f) ~= "function" then error("debug.getproto: function expected", 2) end
            local carrier = newProtoCarrier()
            local r = bridge_raw("mt", "proto", tostring(i or 0), f, carrier)
            if not r[1] then error(tostring(r[2]), 2) end
            if create then return { r[2] } end
            return r[2]
        end
        dbg.getprotos = function(f)
            if type(f) ~= "function" then error("debug.getprotos: function expected", 2) end
            local r = bridge_raw("mt", "pcount", "", f)
            if not r[1] then error(tostring(r[2]), 2) end
            local n = tonumber(r[2]) or 0
            local out = {}
            for i = 1, n do out[i] = dbg.getproto(f, i) end
            return out
        end
        env.debug = dbg
    end
end

-- ---- instance / script enumeration -------------------------------------
local function collectInstances()
    local out, seen = {}, {}
    local function add(inst)
        if inst ~= nil and not seen[inst] then
            seen[inst] = true
            out[#out + 1] = inst
        end
    end
    local ok, desc = pcall(function() return game:GetDescendants() end)
    if ok and type(desc) == "table" then
        for _, inst in ipairs(desc) do add(inst) end
    end
    local ok2, core = pcall(function() return game:GetService("CoreGui") end)
    if ok2 and core ~= nil then
        local ok3, cd = pcall(function() return core:GetDescendants() end)
        if ok3 and type(cd) == "table" then
            for _, inst in ipairs(cd) do add(inst) end
        end
    end
    return out
end

env.getinstances = collectInstances
env.getnilinstances = function() return {} end

local function collectScripts()
    local out = {}
    local ok, desc = pcall(function() return game:GetDescendants() end)
    if ok and type(desc) == "table" then
        for _, inst in ipairs(desc) do
            -- The convention only accepts ModuleScript/LocalScript here; a
            -- plain Script (server-side) placed in the tree is not a script the
            -- client runs and makes the check fail on the first element.
            local ok2, cls = pcall(function() return inst.ClassName end)
            if ok2 and (cls == "ModuleScript" or cls == "LocalScript") then
                out[#out + 1] = inst
            end
        end
    end
    return out
end

env.getscripts = collectScripts
env.getrunningscripts = collectScripts
env.getloadedmodules = function() return {} end
env.getcallingscript = function() return nil end

-- ---- clipboard ----------------------------------------------------------
local function setclipboard(s)
    pcall(function()
        local uis = game:GetService("UserInputService")
        if uis and uis.SetClipboard then pcall(function() uis:SetClipboard(tostring(s)) end) end
    end)
end
env.setclipboard = setclipboard
env.toclipboard = setclipboard


-- ============================== Drawing ==============================
-- Tier 1: the shape surface every ESP calls, drawn as Roblox UI in gethui().
-- This is the same approach imgui-roblox's "Cesium" backend takes, and it needs
-- no guest graphics work: lines are rotated Frames, circles are UICorner
-- squares, text is a TextLabel. Objects are the renderer's, not Luau's, so they
-- live until :Remove() and must be created once, then moved.
local DRAW_HOST
local DRAW_ALL = {}
local DRAW_INDEX, DRAW_NEWINDEX

local DRAW_WHY = "?"
local function drawHost()
    if DRAW_HOST ~= nil and DRAW_HOST.Parent ~= nil then return DRAW_HOST end
    local parent
    pcall(function() parent = gethui() end)
    if parent ~= nil then DRAW_WHY = "gethui" end
    if parent == nil then
        pcall(function() parent = game:GetService("CoreGui") end)
        if parent ~= nil then DRAW_WHY = "CoreGui" end
    end
    if parent == nil then
        pcall(function()
            local lp = game.Players.LocalPlayer
            if lp ~= nil then parent = lp:FindFirstChildWhichIsA("PlayerGui") end
        end)
        if parent ~= nil then DRAW_WHY = "PlayerGui-class" end
    end
    if parent == nil then
        pcall(function()
            local lp = game.Players.LocalPlayer
            if lp ~= nil then parent = lp.PlayerGui end
        end)
        if parent ~= nil then DRAW_WHY = "PlayerGui-prop" end
    end
    if parent == nil then
        DRAW_WHY = "none (lp=" .. tostring(pcall(function() return game.Players.LocalPlayer end)) .. ")"
        return nil
    end
    local gui = Instance.new("ScreenGui")
    gui.Name = "__ollie_drawing"
    gui.ResetOnSpawn = false
    gui.IgnoreGuiInset = true
    gui.DisplayOrder = 2147483647
    gui.Parent = parent
    DRAW_HOST = gui
    return gui
end

local FONTS = {
    [0] = Enum.Font.SourceSans,   -- UI
    [1] = Enum.Font.SourceSans,   -- System
    [2] = Enum.Font.SourceSans,   -- Plex
    [3] = Enum.Font.Code,         -- Monospace
}

local function mkFrame(host, filled)
    local f = Instance.new("Frame")
    f.BorderSizePixel = 0
    f.BackgroundColor3 = Color3.new(1, 1, 1)
    f.BackgroundTransparency = filled and 0 or 1
    f.Visible = false
    f.ZIndex = 1
    f.Parent = host
    return f
end

local function mkLabel(host)
    local l = Instance.new("TextLabel")
    l.BackgroundTransparency = 1
    l.BorderSizePixel = 0
    l.Text = ""
    l.TextColor3 = Color3.new(1, 1, 1)
    l.TextSize = 14
    l.Font = Enum.Font.SourceSans
    l.TextXAlignment = Enum.TextXAlignment.Left
    l.TextYAlignment = Enum.TextYAlignment.Top
    l.Visible = false
    l.ZIndex = 1
    l.Parent = host
    return l
end

-- internals live under a "__" prefix and are read with rawget, so the
-- __newindex path stays the only writer of user-visible properties.
local function applyCommon(self, inst, filled)
    local alpha = tonumber(self.Transparency)
    if alpha == nil then alpha = 1 end
    local c = self.Color
    inst.ZIndex = math.floor(tonumber(self.ZIndex) or 1)
    if c ~= nil then inst.BackgroundColor3 = c end
    if filled and filled ~= self then
        inst.BackgroundTransparency = 1 - alpha
    end
    inst.Visible = self.Visible and true or false
end

local function lineApply(self)
    local from = self.From or Vector2.new(0, 0)
    local to = self.To or Vector2.new(0, 0)
    local d = to - from
    local len = d.Magnitude
    local mid = (from + to) / 2
    local th = tonumber(self.Thickness) or 1
    local f = rawget(self, "__f")
    local alpha = tonumber(self.Transparency) or 1
    local c = self.Color
    f.Position = UDim2.fromOffset(mid.X - len / 2, mid.Y - th / 2)
    f.Size = UDim2.fromOffset(len, th)
    f.Rotation = math.deg(math.atan2(d.Y, d.X))
    f.BackgroundColor3 = c or Color3.new(1, 1, 1)
    f.BackgroundTransparency = 1 - alpha
    f.ZIndex = math.floor(tonumber(self.ZIndex) or 1)
    f.Visible = self.Visible and true or false
end

local function squareApply(self)
    local pos = self.Position or Vector2.new(0, 0)
    local size = self.Size or Vector2.new(0, 0)
    local th = tonumber(self.Thickness) or 1
    local filled = self.Filled and true or false
    local f = rawget(self, "__f")
    local alpha = tonumber(self.Transparency) or 1
    local c = self.Color or Color3.new(1, 1, 1)
    local z = math.floor(tonumber(self.ZIndex) or 1)
    local vis = self.Visible and true or false
    local edges = rawget(self, "__edges")
    if filled then
        f.Position = UDim2.fromOffset(pos.X, pos.Y)
        f.Size = UDim2.fromOffset(size.X, size.Y)
        f.BackgroundColor3 = c
        f.BackgroundTransparency = 1 - alpha
        f.ZIndex = z
        f.Visible = vis
        for i = 1, 4 do edges[i].Visible = false end
    else
        f.Visible = false
        f.BackgroundTransparency = 1
        local w, h = size.X, size.Y
        local rect = {
            { pos.X, pos.Y, w, th },
            { pos.X, pos.Y + h - th, w, th },
            { pos.X, pos.Y, th, h },
            { pos.X + w - th, pos.Y, th, h },
        }
        for i = 1, 4 do
            local e = edges[i]
            e.Position = UDim2.fromOffset(rect[i][1], rect[i][2])
            e.Size = UDim2.fromOffset(rect[i][3], rect[i][4])
            e.BackgroundColor3 = c
            e.BackgroundTransparency = 1 - alpha
            e.ZIndex = z
            e.Visible = vis
        end
    end
end

local function circleApply(self)
    local pos = self.Position or Vector2.new(0, 0)
    local r = tonumber(self.Radius) or 0
    local th = tonumber(self.Thickness) or 1
    local filled = self.Filled and true or false
    local f = rawget(self, "__f")
    local alpha = tonumber(self.Transparency) or 1
    local c = self.Color or Color3.new(1, 1, 1)
    f.Position = UDim2.fromOffset(pos.X - r, pos.Y - r)
    f.Size = UDim2.fromOffset(r * 2, r * 2)
    f.BackgroundColor3 = c
    f.BackgroundTransparency = filled and (1 - alpha) or 1
    f.ZIndex = math.floor(tonumber(self.ZIndex) or 1)
    f.Visible = self.Visible and true or false
    local corner = rawget(self, "__corner")
    if corner == nil then
        corner = Instance.new("UICorner")
        corner.CornerRadius = UDim.new(0.5, 0)
        corner.Parent = f
        rawset(self, "__corner", corner)
    end
    local ring = rawget(self, "__ring")
    if not filled then
        if ring == nil then
            ring = Instance.new("UIStroke")
            ring.ApplyStrokeMode = Enum.ApplyStrokeMode.Border
            ring.Parent = f
            rawset(self, "__ring", ring)
        end
        ring.Thickness = th
        ring.Color = c
        ring.Transparency = 1 - alpha
        ring.Enabled = true
        f.BackgroundTransparency = 1
    elseif ring ~= nil then
        ring.Enabled = false
    end
end

local function textApply(self)
    local pos = self.Position or Vector2.new(0, 0)
    local l = rawget(self, "__f")
    local alpha = tonumber(self.Transparency) or 1
    l.Text = tostring(self.Text or "")
    l.TextSize = math.floor(tonumber(self.Size) or 14)
    l.Font = FONTS[math.floor(tonumber(self.Font) or 0)] or Enum.Font.SourceSans
    l.TextColor3 = self.Color or Color3.new(1, 1, 1)
    l.TextTransparency = 1 - alpha
    l.ZIndex = math.floor(tonumber(self.ZIndex) or 1)
    l.Visible = self.Visible and true or false
    local outline = self.Outline and true or false
    l.TextStrokeTransparency = outline and (1 - alpha) or 1
    l.TextStrokeColor3 = self.OutlineColor or Color3.new(0, 0, 0)
    if self.Center then
        l.AnchorPoint = Vector2.new(0.5, 0)
        l.TextXAlignment = Enum.TextXAlignment.Center
        l.Position = UDim2.fromOffset(pos.X, pos.Y)
    else
        l.AnchorPoint = Vector2.new(0, 0)
        l.TextXAlignment = Enum.TextXAlignment.Left
        l.Position = UDim2.fromOffset(pos.X, pos.Y)
    end
    l.Size = UDim2.fromOffset(4096, l.TextSize * 2)
end

local function imageApply(self)
    local pos = self.Position or Vector2.new(0, 0)
    local size = self.Size or Vector2.new(0, 0)
    local l = rawget(self, "__f")
    local alpha = tonumber(self.Transparency) or 1
    local data = self.Data
    if type(data) == "string" and data ~= "" then
        if data:match("^rbx") then
            l.Image = data
        else
            l.Image = "rbxassetid://" .. data:gsub("%D", "")
        end
    end
    l.Position = UDim2.fromOffset(pos.X, pos.Y)
    l.Size = UDim2.fromOffset(size.X, size.Y)
    l.ImageColor3 = self.Color or Color3.new(1, 1, 1)
    l.ImageTransparency = 1 - alpha
    l.ZIndex = math.floor(tonumber(self.ZIndex) or 1)
    l.Visible = self.Visible and true or false
end

local function edgesApply(self) -- triangle / quad: outline only
    local pts = rawget(self, "__pts")
    local f = rawget(self, "__f")
    local alpha = tonumber(self.Transparency) or 1
    local c = self.Color or Color3.new(1, 1, 1)
    local th = tonumber(self.Thickness) or 1
    local z = math.floor(tonumber(self.ZIndex) or 1)
    local vis = self.Visible and true or false
    local list = {}
    if rawget(self, "__kind") == "Triangle" then
        list = { self.PointA, self.PointB, self.PointC }
    else
        list = { self.PointA, self.PointB, self.PointC, self.PointD }
    end
    local n = #list
    for i = 1, n do
        local a = list[i]
        local b = list[i % n + 1]
        local e = pts[i]
        if a == nil or b == nil then
            e.Visible = false
        else
            local d = b - a
            local len = d.Magnitude
            local mid = (a + b) / 2
            e.Position = UDim2.fromOffset(mid.X - len / 2, mid.Y - th / 2)
            e.Size = UDim2.fromOffset(len, th)
            e.Rotation = math.deg(math.atan2(d.Y, d.X))
            e.BackgroundColor3 = c
            e.BackgroundTransparency = 1 - alpha
            e.ZIndex = z
            e.Visible = vis
        end
    end
    f.Visible = false
end

local DRAWS = {
    Line = true, Square = true, Circle = true, Text = true,
    Image = true, Triangle = true, Quad = true,
}

local function newObject(kind)
    local host = drawHost()
    if host == nil then error("Drawing.new: no gui host (" .. tostring(DRAW_WHY) .. ")", 2) end
    if not DRAWS[kind] then error("Drawing.new: unknown type " .. tostring(kind), 2) end

    local self = {}
    local defaults = { Visible = false, ZIndex = 1, Transparency = 1,
                       Color = Color3.new(1, 1, 1) }

    if kind == "Line" then
        rawset(self, "__f", mkFrame(host, true))
        rawset(self, "__apply", lineApply)
        defaults.From = Vector2.new(0, 0)
        defaults.To = Vector2.new(0, 0)
        defaults.Thickness = 1
    elseif kind == "Square" then
        rawset(self, "__f", mkFrame(host, true))
        local edges = {}
        for i = 1, 4 do edges[i] = mkFrame(host, true) end
        rawset(self, "__edges", edges)
        rawset(self, "__apply", squareApply)
        defaults.Position = Vector2.new(0, 0)
        defaults.Size = Vector2.new(0, 0)
        defaults.Thickness = 1
        defaults.Filled = true
    elseif kind == "Circle" then
        rawset(self, "__f", mkFrame(host, true))
        rawset(self, "__apply", circleApply)
        defaults.Position = Vector2.new(0, 0)
        defaults.Radius = 0
        defaults.Thickness = 1
        defaults.Filled = true
    elseif kind == "Text" then
        rawset(self, "__f", mkLabel(host))
        rawset(self, "__apply", textApply)
        defaults.Position = Vector2.new(0, 0)
        defaults.Text = ""
        defaults.Size = 14
        defaults.Center = false
        defaults.Outline = false
        defaults.OutlineColor = Color3.new(0, 0, 0)
        defaults.Font = 0
    elseif kind == "Image" then
        local l = Instance.new("ImageLabel")
        l.BackgroundTransparency = 1
        l.BorderSizePixel = 0
        l.Visible = false
        l.Parent = host
        rawset(self, "__f", l)
        rawset(self, "__apply", imageApply)
        defaults.Position = Vector2.new(0, 0)
        defaults.Size = Vector2.new(0, 0)
        defaults.Data = ""
    elseif kind == "Triangle" then
        rawset(self, "__f", mkFrame(host, false))
        local pts = {}
        for i = 1, 3 do pts[i] = mkFrame(host, true) end
        rawset(self, "__pts", pts)
        rawset(self, "__apply", edgesApply)
        defaults.PointA = Vector2.new(0, 0)
        defaults.PointB = Vector2.new(0, 0)
        defaults.PointC = Vector2.new(0, 0)
        defaults.Thickness = 1
        defaults.Filled = false
    elseif kind == "Quad" then
        rawset(self, "__f", mkFrame(host, false))
        local pts = {}
        for i = 1, 4 do pts[i] = mkFrame(host, true) end
        rawset(self, "__pts", pts)
        rawset(self, "__apply", edgesApply)
        defaults.PointA = Vector2.new(0, 0)
        defaults.PointB = Vector2.new(0, 0)
        defaults.PointC = Vector2.new(0, 0)
        defaults.PointD = Vector2.new(0, 0)
        defaults.Thickness = 1
        defaults.Filled = false
    end

    rawset(self, "__kind", kind)
    rawset(self, "__v", {})
    rawset(self, "__defaults", defaults)
    rawset(self, "__exists", true)
    rawset(self, "__remove", function(s)
        if not rawget(s, "__exists") then return end
        rawset(s, "__exists", false)
        for _, inst in ipairs({ rawget(s, "__f") }) do
            pcall(function() inst:Destroy() end)
        end
        for _, key in ipairs({ "__edges", "__pts" }) do
            local set = rawget(s, key)
            if set then
                for _, inst in ipairs(set) do pcall(function() inst:Destroy() end) end
            end
        end
        DRAW_ALL[s] = nil
    end)
    DRAW_ALL[self] = true
    return setmetatable(self, { __index = DRAW_INDEX, __newindex = DRAW_NEWINDEX })
end

DRAW_INDEX = function(self, k)
    if k == "__OBJECT_EXISTS" then return rawget(self, "__exists") end
    if type(k) == "string" and k:sub(1, 2) == "__" then return rawget(self, k) end
    if k == "Remove" or k == "Destroy" then return rawget(self, "__remove") end
    if k == "TextBounds" then
        local b = nil
        pcall(function()
            local ts = game:GetService("TextService")
            local font = FONTS[math.floor(tonumber(self.Font) or 0)] or Enum.Font.SourceSans
            local size = math.floor(tonumber(self.Size) or 14)
            local v = ts:GetTextSize(tostring(self.Text or ""), size, font, Vector2.new(4096, 4096))
            b = Vector2.new(v.X, v.Y)
        end)
        return b or Vector2.new(0, 0)
    end
    local v = rawget(self, "__v")[k]
    if v ~= nil then return v end
    return rawget(self, "__defaults")[k]
end

DRAW_NEWINDEX = function(self, k, v)
    if type(k) ~= "string" or k:sub(1, 2) == "__" then
        rawset(self, k, v)
        return
    end
    rawget(self, "__v")[k] = v
    local ok = pcall(rawget(self, "__apply"), self)
    if not ok and k == "Visible" and v then
        -- a bad value on an earlier property must not make the object vanish
        pcall(rawget(self, "__apply"), self)
    end
end

local function isDrawObj(x)
    return type(x) == "table" and rawget(x, "__exists") ~= nil
end

env.Drawing = {
    new = function(kind) return newObject(kind) end,
    Fonts = { UI = 0, System = 1, Plex = 2, Monospace = 3 },
}
env.isrenderobj = function(x) return isDrawObj(x) and rawget(x, "__exists") == true end
env.getrenderproperty = function(x, k)
    if not isDrawObj(x) then return nil end
    return x[k]
end
env.setrenderproperty = function(x, k, v)
    if not isDrawObj(x) then return end
    x[k] = v
end
env.cleardrawcache = function()
    for obj in next, DRAW_ALL do
        local rm = rawget(obj, "__remove")
        if rm then pcall(rm, obj) end
    end
    DRAW_ALL = {}
    if DRAW_HOST ~= nil then
        pcall(function() DRAW_HOST:Destroy() end)
        DRAW_HOST = nil
    end
end

-- ============================== UNC surface ==============================
-- Unified Naming Convention surface (unified-naming-convention/NamingStandard).
-- Everything below lands on the chunk environment. Process work goes through the
-- bridge (hash, lz4, compile, fs, http); pure-Lua items are implemented here.
-- Where the client exposes no path to an engine internal (closure prototypes,
-- hidden properties, the raw metatable of a locked Instance) the function
-- exists and refuses with a clear message instead of corrupting memory.

-- ---- cloneref / compareinstances -----------------------------------------
-- A forwarding proxy: distinct for ==, reads and writes land on the original.
-- The __type metafield keeps typeof() reporting "Instance".
local cloneOf = setmetatable({}, { __mode = "k" })
local cloneSrc = setmetatable({}, { __mode = "k" })
local function unwrapInst(x)
    return cloneSrc[x] or x
end
local function cloneref(x)
    -- Identity, deliberately. A Lua table cannot stand in for an Instance: the
    -- engine rejects `proxy:GetChildren()` with "Expected ':' not '.' calling
    -- member function" because the first argument is a table, not a userdata.
    -- Infinite Yield caches every service through `cloneref(game:GetService(name))`
    -- and then calls methods on the result, so a forwarding proxy kills it at
    -- `HttpService:JSONEncode` (IY:2956) before the window is built.
    -- Real executors clone the reference inside the engine; until that is
    -- bridged, returning the same instance is the only usable semantic.
    return x
end
env.cloneref = cloneref
env.compareinstances = function(a, b) return unwrapInst(a) == unwrapInst(b) end

-- ---- cache ---------------------------------------------------------------
-- The instance cache belongs to the client; this is the executor's view of it.
local invalidated = setmetatable({}, { __mode = "k" })
env.cache = {
    invalidate = function(inst)
        if inst ~= nil then invalidated[unwrapInst(inst)] = true end
    end,
    iscached = function(inst)
        return inst ~= nil and not invalidated[unwrapInst(inst)]
    end,
    replace = function(inst, replacement)
        if inst ~= nil then invalidated[unwrapInst(inst)] = true end
        return replacement
    end,
}

-- ---- closures ------------------------------------------------------------
local executorC = setmetatable({}, { __mode = "k" })
local function isC(f)
    if type(f) ~= "function" then return false end
    if executorC[f] then return true end
    if dbgInfo then
        local ok, src = pcall(dbgInfo, f, "s")
        if ok then return src == "[C]" end
    end
    return false
end
env.iscclosure = isC
env.islclosure = function(f) return type(f) == "function" and not isC(f) end

-- Distinct wrapper, tagged so iscclosure/isexecutorclosure classify it the way
-- a native C closure would. This is the one place the shim trades identity for
-- classification; everything else keeps the original function.
local function newcclosure(f)
    if type(f) ~= "function" then error("newcclosure: function expected", 2) end
    if executorC[f] then return f end
    local wrapper = function(...) return f(...) end
    executorC[wrapper] = true
    return wrapper
end
env.newcclosure = newcclosure
env.isnewcclosure = function(f) return executorC[f] == true end
env.newlclosure = function(f) return f end

env.clonefunction = function(f)
    if type(f) ~= "function" then error("clonefunction: function expected", 2) end
    local copy = function(...) return f(...) end
    if isC(f) then executorC[copy] = true end
    return copy
end

-- A Luau closure reached from a chunk we compiled is ours; engine C closures
-- such as print are not.
env.isexecutorclosure = function(f)
    if type(f) ~= "function" then return false end
    if executorC[f] then return true end
    return not isC(f)
end
env.checkclosure = env.isexecutorclosure
env.isourclosure = env.isexecutorclosure

-- ---- closure hook ---------------------------------------------------------
-- The native side validates Proto/Closure offsets against live closures before
-- writing (see do_hook in exec_hook.cpp). The replacement is reached through
-- `shared`, which every Roblox environment has, so the stub needs no upvalues;
-- the target closure keeps its own allocation. The returned original is a
-- carrier with 32 upvalue slots retargeted at the original Proto.
local hookStore = type(sharedTable) == "table" and sharedTable or {}
if type(hookStore.__ollie_hooks) ~= "table" then hookStore.__ollie_hooks = {} end
if type(hookStore.__ollie_stubs) ~= "table" then hookStore.__ollie_stubs = {} end
local hookSeq = 0
local hookedFuncs = setmetatable({}, { __mode = "k" })
local carrierNames, carrierValues = {}, {}
for i = 1, 32 do
    carrierNames[i] = "v" .. i
    -- Runtime expressions, not literals: constant values get folded into the
    -- Proto and the closure then captures nothing, so the carrier had zero
    -- upvalue slots to copy into.
    carrierValues[i] = "tick()+" .. tostring(i)
end
local carrierList = table.concat(carrierNames, ",")
local carrierVals = table.concat(carrierValues, ",")
-- The locals must be initialised. A captured local that is never assigned is
-- dropped by this compiler, and a carrier with zero upvalues cannot receive the
-- target's upvalues (the layout probe read 0 where 32 was expected).
local carrierSource = "local " .. carrierList .. " = " .. carrierVals
    .. "\nreturn function() return " .. carrierList .. " end"

local function hookfunction(f, replacement)
    if type(f) ~= "function" then error("hookfunction: function expected", 2) end
    if type(replacement) ~= "function" then
        error("hookfunction: replacement must be a function", 2)
    end
    if isC(f) then error("hookfunction: C closures are not supported", 2) end
    hookSeq = hookSeq + 1
    local id = hookSeq
    local nonce = tostring(id) .. "_" .. tostring(Random.new():NextInteger(1, 0x7fffffff))
    local upvalue = "OLLIE_UPV_" .. nonce
    local oneName = "=ollie_one_" .. nonce
    local stubName = "=ollie_stub_" .. nonce
    local carryName = "=ollie_carry_" .. nonce
    -- The probe closure must own exactly one upvalue. A plain string local is
    -- constant-folded away by this compiler (the returned closure then has
    -- zero upvalues and the C layout probe refuses the hook), so the value is
    -- produced at runtime instead.
    local one = loadstring(
        "local u = table.concat({" .. string.format("%q", upvalue) .. "})\n"
            .. "return function() return u end",
        oneName)
    if type(one) ~= "function" then error("hookfunction: probe chunk failed", 2) end
    one = one()
    local carrier = loadstring(carrierSource, carryName)
    if type(carrier) ~= "function" then error("hookfunction: carrier chunk failed", 2) end
    carrier = carrier()
    local stub = loadstring(
        "return function(...) local s = shared or _G; "
            .. "return s.__ollie_hooks[" .. id .. "](...) end",
        stubName)
    if type(stub) ~= "function" then error("hookfunction: stub chunk failed", 2) end
    stub = stub()
    hookStore.__ollie_hooks[id] = replacement
    hookStore.__ollie_stubs[id] = stub
    local meta = table.concat({ nonce, oneName, stubName, carryName, upvalue }, "\n")
    local r = bridge_raw("hook", meta, f, stub, carrier, one, print)
    if not r[1] then
        hookStore.__ollie_hooks[id] = nil
        hookStore.__ollie_stubs[id] = nil
        error(tostring(r[2]), 2)
    end
    hookedFuncs[f] = true
    return r[2]
end
env.hookfunction = hookfunction
env.replaceclosure = hookfunction
env.isfunctionhooked = function(f) return hookedFuncs[f] == true end

-- ---- console -------------------------------------------------------------
local function rconsoleprint(s) print(tostring(s)) end
env.rconsoleprint = rconsoleprint
env.consoleprint = rconsoleprint
env.rconsolecreate = function() end
env.consolecreate = env.rconsolecreate
env.rconsoledestroy = function() end
env.consoledestroy = env.rconsoledestroy
env.rconsoleclear = function() end
env.consoleclear = env.rconsoleclear
env.rconsolesettitle = function() end
env.rconsolename = env.rconsolesettitle
env.consolesettitle = env.rconsolesettitle
env.rconsoleinput = function() return "" end
env.consoleinput = env.rconsoleinput

-- ---- crypt ---------------------------------------------------------------
-- base64/hmac/keystream are the pure-Lua parts above; hashes come from the
-- native bridge. generatebytes/generatekey return base64, which is what the
-- convention's callers decode.
local uncRng = Random.new()
local function randomBytes(n)
    n = math.floor(tonumber(n) or 16)
    if n < 0 then n = 0 end
    local t = {}
    for i = 1, n do t[i] = string.char(uncRng:NextInteger(0, 255)) end
    return table.concat(t)
end

local function crypt_hash(data, algo)
    local r = rpc_multi("hash", tostring(data), tostring(algo or "sha256"))
    if not r[1] then error(tostring(r[2]), 2) end
    return r[2]
end

local function crypt_crypt(data, key, iv)
    data = tostring(data)
    local ks = keystream(tostring(key or "") .. tostring(iv or ""), #data)
    local out = {}
    for i = 1, #data do out[i] = string.char(bxor(data:byte(i), ks:byte(i))) end
    return table.concat(out)
end

local function crypt_encrypt(data, key, iv)
    key = key or randomBytes(32)
    iv = iv or randomBytes(16)
    return crypt_crypt(data, key, iv), iv
end

env.crypt = {
    base64encode = b64encode,
    base64decode = b64decode,
    base64_encode = b64encode,
    base64_decode = b64decode,
    base64 = { encode = b64encode, decode = b64decode },
    hash = crypt_hash,
    hmac = hmac,
    encrypt = crypt_encrypt,
    decrypt = function(data, key, iv) return crypt_crypt(data, key, iv) end,
    generatebytes = function(n) return b64encode(randomBytes(n)) end,
    generatekey = function(n) return b64encode(randomBytes(n or 32)) end,
    random = function(a, b)
        if b == nil then return uncRng:NextInteger(0, math.floor(tonumber(a) or 255)) end
        return uncRng:NextInteger(math.floor(a), math.floor(b))
    end,
}
env.base64 = env.crypt.base64

-- ---- input ---------------------------------------------------------------
env.isrbxactive = function()
    local ok, v = pcall(function()
        return game:GetService("UserInputService").WindowFocused
    end)
    if ok and type(v) == "boolean" then return v end
    return true
end
env.isgameactive = env.isrbxactive

local function inputNoop() end
env.mouse1click = inputNoop
env.mouse1press = inputNoop
env.mouse1release = inputNoop
env.mouse2click = inputNoop
env.mouse2press = inputNoop
env.mouse2release = inputNoop
env.mousemoveabs = inputNoop
env.mousemoverel = inputNoop
env.mousescroll = inputNoop
env.setfpscap = inputNoop
env.messagebox = function(text) print("[messagebox] " .. tostring(text or "")) end
env.queue_on_teleport = inputNoop
env.queueonteleport = inputNoop

-- ---- instances -----------------------------------------------------------
env.fireclickdetector = inputNoop
env.fireproximityprompt = inputNoop
env.getconnections = emptyList
env.gethiddenproperty = function() return nil, false end
env.sethiddenproperty = function() return false end
env.isscriptable = function(inst, prop)
    return pcall(function() return inst[prop] end)
end
env.setscriptable = function() return false end
env.setrbxclipboard = setclipboard

env.getcallbackvalue = function(inst, prop)
    local ok, v = pcall(function() return inst[prop] end)
    if ok then return v end
    return nil
end

-- Instance.new is wrapped only to keep a bounded strong reference list: the
-- client has no enumerable heap here, so this is what lets getnilinstances
-- return anything at all. The instances themselves are untouched.
local rawInstance = Instance
local trackedInstances = {}
local trackedCount = 0
local function trackInstance(inst)
    trackedCount = trackedCount + 1
    trackedInstances[trackedCount % 512] = inst
end
local instanceProxy = setmetatable({}, {
    __index = function(_, k)
        if k == "new" then
            return function(className, parent)
                local inst = rawInstance.new(className)
                trackInstance(inst)
                if parent ~= nil then inst.Parent = parent end
                return inst
            end
        end
        return rawInstance[k]
    end,
    __newindex = function(_, k, v) rawInstance[k] = v end,
    __tostring = function() return tostring(rawInstance) end,
})
env.Instance = instanceProxy
env.getnilinstances = function()
    local out, seen = {}, {}
    for i = 0, 511 do
        local inst = trackedInstances[i]
        if inst ~= nil and not seen[inst] then
            seen[inst] = true
            local ok, parent = pcall(function() return inst.Parent end)
            if ok and parent == nil then out[#out + 1] = inst end
        end
    end
    return out
end

-- ---- metatables ----------------------------------------------------------
-- The client locks table metatables behind __metatable and gates Instance
-- metatables entirely, so the raw pointer work happens in the hook (op "mt"),
-- against offsets read out of this build: LuaTable readonly@0x03, lsizenode@0x04,
-- metatable@0x10, node@0x28.
local function mtCall(sub, arg, ...)
    local r = bridge_raw("mt", sub, arg or "", ...)
    if not r[1] then return nil, tostring(r[2]) end
    return table.unpack(r, 2, r.n)
end

env.getrawmetatable = function(x)
    local mt = mtCall("get", "", x)
    if mt ~= nil then return mt end
    local ok, m = pcall(getmetatable, x)
    if ok and type(m) == "table" then return m end
    return nil
end
env.setrawmetatable = function(x, mt)
    local ok, err = mtCall("set", "", x, mt)
    if not ok then error("setrawmetatable: " .. tostring(err), 2) end
    return x
end
env.isreadonly = function(t)
    return type(t) == "table" and table.isfrozen(t) or false
end
env.setreadonly = function(t, state)
    if type(t) ~= "table" then return end
    local ok, err = mtCall("readonly", state and "1" or "0", t)
    if not ok then error("setreadonly: " .. tostring(err), 2) end
end
env.hookmetamethod = function(obj, name, replacement)
    if type(name) ~= "string" then
        error("hookmetamethod: metamethod name expected", 2)
    end
    if type(replacement) ~= "function" then
        error("hookmetamethod: replacement must be a function", 2)
    end
    if name == "__namecall" and obj ~= nil and rawequal(obj, env.game) then
        local mt = getmetatable(env.game)
        local old = namecallHook
        namecallHook = replacement
        if type(mt) == "table" then mt.__index = proxyIndexHook end
        if type(old) == "function" then return old end
        -- The reference performs the lookup the wrapper intercepted.
        return function(self, ...)
            local f, m = namecallResolved, namecallCurrent
            namecallCurrent, namecallResolved = nil, nil
            if type(f) ~= "function" then
                error("hookmetamethod: no namecall is in progress (" .. tostring(m) .. ")", 2)
            end
            return f(self, ...)
        end
    end
    local old, err = mtCall("hookmm", "", obj, name, replacement)
    if type(old) ~= "function" then
        error("hookmetamethod: " .. tostring(err or (name .. " is not a function")), 2)
    end
    return old
end

-- ---- codec ---------------------------------------------------------------
env.lz4compress = function(s)
    local r = rpc_multi("lz4", tostring(s), "compress")
    if not r[1] then error(tostring(r[2]), 2) end
    return r[2]
end
env.lz4decompress = function(s, size)
    local want = math.floor(tonumber(size) or 0)
    local r = rpc_multi("lz4", tostring(s), "decompress:" .. tostring(want))
    if not r[1] then error(tostring(r[2]), 2) end
    return r[2]
end

-- ---- assets --------------------------------------------------------------
-- The convention wants an rbxasset:// URL. The file lives under execfs, so a
-- URL keeps callers from blocking on a download for bytes we already own.
env.getcustomasset = function(path)
    local p = tostring(path or ""):gsub("^%./", ""):gsub("^/+", "")
    return "rbxasset://execfs/" .. p
end
env.getsynasset = env.getcustomasset
env.dofile = function(path)
    local fn, err = loadfile(path)
    if type(fn) ~= "function" then error("dofile: " .. tostring(err or path), 2) end
    return fn()
end

-- ---- scripts -------------------------------------------------------------
local function resolvePath(path)
    if typeof(path) == "Instance" then return path end
    if type(path) ~= "string" then return nil end
    local p = path:gsub("^%s+", ""):gsub("%s+$", "")
    p = p:gsub("^game[%./:]", ""):gsub("^/+", "")
    local cur = game
    for seg in string.gmatch(p, "[^%./:]+") do
        local nxt = cur:FindFirstChild(seg)
        if not nxt and cur == game then
            pcall(function() nxt = game:GetService(seg) end)
        end
        if not nxt then return nil end
        cur = nxt
    end
    if cur == game and p ~= "" then return nil end
    return cur
end

local function scriptCapture(inst, rawPath)
    local qs, seen = {}, {}
    local function add(q)
        if type(q) == "string" and q ~= "" and not seen[q] then
            seen[q] = true
            qs[#qs + 1] = q
        end
    end
    if type(rawPath) == "string" then
        add(rawPath)
        add((rawPath:gsub("^%s+", ""):gsub("%s+$", "")))
        add((rawPath:gsub("^game[%./:]", "")))
    end
    if inst ~= nil then
        local full
        pcall(function() full = inst:GetFullName() end)
        if type(full) == "string" then
            add(full)
            add("game." .. full)
            local svc, rest = full:match("^([^%.]+)%.(.+)$")
            if svc and rest then
                add("=" .. svc .. "." .. rest)
                add("=" .. rest)
            end
        end
        local name
        pcall(function() name = inst.Name end)
        if type(name) == "string" then add(name) end
    end
    for _, q in ipairs(qs) do
        local ok, r = pcall(function() return bridge_raw("bc", q, "") end)
        if ok and r[1] then
            return tostring(r[2]), tostring(r[3] or q)
        end
    end
    return nil, nil
end

env.getbytecodechunks = function()
    local ok, r = pcall(function() return bridge_raw("bclist", "", "") end)
    if ok and r[1] then
        local out = {}
        for line in tostring(r[2]):gmatch("[^\n]+") do out[#out + 1] = line end
        return out
    end
    return {}
end

env.getscriptbytecode = function(script)
    local inst = resolvePath(script)
    local bc = scriptCapture(inst, script)
    if type(bc) == "string" and bc ~= "" then return bc end
    -- Fallback for contexts where Source is readable (Studio/plugin threads):
    -- compile locally exactly as before.
    local src = nil
    pcall(function() if inst ~= nil then src = inst.Source end end)
    if type(src) ~= "string" or src == "" then return "" end
    local ok, compiled = pcall(function()
        local r = rpc_multi("compile", src, "=" .. tostring(inst.Name))
        if not r[1] then error(tostring(r[2]), 2) end
        return r[2]
    end)
    return ok and compiled or ""
end

env.extractscriptbytecode = function(path, outPath)
    local bc, chunk = scriptCapture(resolvePath(path), path)
    if type(bc) ~= "string" or bc == "" then
        error("extractscriptbytecode: no loaded script matches " .. tostring(path), 2)
    end
    if outPath and outPath ~= "" then
        writefile(tostring(outPath), bc)
        return bc, chunk, tostring(outPath)
    end
    return bc, chunk
end
env.extract_bytecode = env.extractscriptbytecode
env.getscripthash = function(script)
    local src = nil
    pcall(function() src = script.Source end)
    if type(src) ~= "string" then src = tostring(script) end
    return crypt_hash(src, "sha256")
end
env.getscriptclosure = function(script)
    local src = nil
    pcall(function() src = script.Source end)
    if type(src) ~= "string" or src == "" then
        return nil, "getscriptclosure: source unavailable"
    end
    return loadstring(src, "=" .. tostring(script.Name))
end
env.getscriptfunction = env.getscriptclosure
env.getsenv = function() return nil end

local function moduleScripts()
    local out = {}
    local ok, desc = pcall(function() return game:GetDescendants() end)
    if ok and type(desc) == "table" then
        for _, inst in ipairs(desc) do
            local ok2, is = pcall(function() return inst:IsA("ModuleScript") end)
            if ok2 and is then out[#out + 1] = inst end
        end
    end
    return out
end
env.getloadedmodules = moduleScripts
env.getrunningscripts = function()
    local out = {}
    local ok, desc = pcall(function() return game:GetDescendants() end)
    if ok and type(desc) == "table" then
        for _, inst in ipairs(desc) do
            local ok2, is = pcall(function()
                return inst:IsA("ModuleScript") or inst:IsA("LocalScript")
            end)
            if ok2 and is then out[#out + 1] = inst end
        end
    end
    return out
end
env.getgc = function()
    local out = {}
    for _, v in pairs(env) do
        if type(v) == "function" then out[#out + 1] = v end
    end
    return out
end
env.getreg = function() return {} end
env.getrunningthreads = function() return {} end

-- ---- thread identity -----------------------------------------------------
-- The value is per Lua thread; Roblox's own capability mask is not writable
-- from here, so this reflects what a script set, not a real privilege change.
local identityByThread = setmetatable({}, { __mode = "k" })
local identityMain = 8
env.getthreadidentity = function()
    local co = coroutine.running()
    if co == nil then return identityMain end
    local v = identityByThread[co]
    if v == nil then return identityMain end
    return v
end
env.getidentity = env.getthreadidentity
env.getthreadcontext = env.getthreadidentity
env.setthreadidentity = function(n)
    n = math.floor(tonumber(n) or 8)
    local co = coroutine.running()
    if co == nil then identityMain = n else identityByThread[co] = n end
end
env.setidentity = env.setthreadidentity
env.setthreadcontext = env.setthreadidentity

-- ---- WebSocket -----------------------------------------------------------
-- Shape-compatible object: Send raises and Close clears the callbacks until a
-- transport exists. connect() does not touch the network.
local WebSocketProto = {}
WebSocketProto.__index = WebSocketProto
function WebSocketProto:Send()
    error("WebSocket:Send: transport is not implemented", 2)
end
function WebSocketProto:Close()
    self.OnMessage = nil
    self.OnClose = nil
end
env.WebSocket = {
    connect = function(url)
        return setmetatable({
            Url = tostring(url),
            Connected = true,
            OnMessage = {},
            OnClose = {},
        }, WebSocketProto)
    end,
}

-- ---- connections ---------------------------------------------------------
-- getconnections() lists the Lua callbacks attached to a signal. The engine's
-- own connection list is C++ (the callback is behind a LuaConnection wrapper,
-- not a raw closure), so the shim tracks what it can see: Connect/Once calls
-- made through the shared signal metatable. The metatable is patched once, at
-- environment build, from a throwaway BindableEvent.
local connStore = setmetatable({}, { __mode = "k" })
local signalsPatched = false
local connSeq = 0

local function connectionRecord(sig, fn, real)
    connSeq = connSeq + 1
    local rec
    local function connectAgain()
        local nmt = env.getrawmetatable(sig)
        local oi = type(nmt) == "table" and rawget(nmt, "__index")
        if type(oi) ~= "function" then return nil end
        return oi(sig, "Connect")(sig, fn)
    end
    rec = {
        Enabled = true,
        ForeignState = false,
        LuaConnection = true,
        Function = fn,
        Thread = coroutine.running() or nil,
        Fire = function(_, ...) return fn(...) end,
        Defer = function(_, ...) return task.defer(fn, ...) end,
        Disconnect = function()
            rec.Enabled = false
            if real then pcall(function() real:Disconnect() end) end
            real = nil
        end,
        Disable = function()
            rec.Enabled = false
            if real then pcall(function() real:Disconnect() end) end
            real = nil
        end,
        Enable = function()
            if rec.Enabled then return end
            real = connectAgain()
            rec.Enabled = real ~= nil
        end,
    }
    return rec
end

local function ensureSignalTracking(sig)
    if signalsPatched then return true end
    local mt = env.getrawmetatable(sig)
    if type(mt) ~= "table" then return false end
    local origIndex = rawget(mt, "__index")
    if type(origIndex) ~= "function" then return false end
    local wrapper = function(self, key)
        local v = origIndex(self, key)
        if (key == "Connect" or key == "Once") and type(v) == "function" then
            return function(s, fn, ...)
                if type(fn) ~= "function" then return v(s, fn, ...) end
                local ok, real = pcall(v, s, fn, ...)
                if not ok then error(real, 2) end
                local list = connStore[s]
                if not list then list = {}; connStore[s] = list end
                list[#list + 1] = connectionRecord(s, fn, real)
                return real
            end
        end
        return v
    end
    local old = mtCall("hookmm", "", sig, "__index", wrapper)
    if type(old) ~= "function" then return false end
    signalsPatched = true
    return true
end

env.getconnections = function(sig)
    if type(sig) ~= "userdata" then return {} end
    ensureSignalTracking(sig)
    local list = connStore[sig]
    if type(list) ~= "table" then return {} end
    local out = {}
    for i = 1, #list do out[i] = list[i] end
    return out
end
env.getconnection = env.getconnections

do
    local ok, sig = pcall(function() return Instance.new("BindableEvent").Event end)
    if ok and sig ~= nil then pcall(ensureSignalTracking, sig) end
end

return env
