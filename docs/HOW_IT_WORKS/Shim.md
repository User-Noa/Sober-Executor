# exec/shim.lua — the chunk environment contract

The shim runs on the child thread before every user chunk. It builds the table
that `luau_load` hands to the chunk as its environment, and it caches that table
in `shared.__ollie_env` so `getgenv()` is stable for the life of a VM.

The client blocks `getfenv`/`setfenv`, and `_G` here is Roblox's shared
cross-script table, so every global is copied in **by name** at the top of the
file. If a global is missing from that list the chunk sees `nil` for it.

Two VMs alternate between injections. `shared` is per-VM, so `getgenv()` is one
environment per VM, not one per process: a global written by one job is not
visible to the next job if the pump lands on the other VM.

## Service resolution

`game` is a proxy. `game:GetService(name)` resolves the name as a **property
read on the real DataModel** first, because Roblox's own `GetService` returns
`nil` for services the calling thread lacks a capability for, while the property
read succeeds.

Three special cases exist because a generic stand-in breaks real scripts.

### CoreGui → PlayerGui

`game.CoreGui` is `nil` on this client (verified: `typeof(game.CoreGui) == "nil"`
while `COREGUI:GetGuiObjectsAtPosition` works on PlayerGui).

A no-op stub breaks Infinite Yield twice:

* `Services.CoreGui` is truthy, so IY's own `COREGUI = Services.CoreGui or
  PlayerGui` fallback never runs, and its ScreenGui is parented into a plain
  Lua table — the window never appears.
* `COREGUI:GetGuiObjectsAtPosition(x, y)` returns nothing, so
  `for _, gui in pairs(guisAtPosition)` in `checkTT` raises
  `invalid argument #1 to 'pairs' (table expected, got nil)` on every mouse
  move. `IYMouse.Move:Connect(checkTT)` makes that look like a fly bug.

`PlayerGui` implements the same `BasePlayerGui` surface, is writable, and is
what IY falls back to itself. The resolver returns a proxy over it (the proxy
also turns a `nil` `GetGuiObjectsAtPosition` into `{}`).

### UserInputService → desktop

Sober reports `Enum.Platform.Android`, so IY sets
`IsOnMobile = true` and routes `fly`, `noclip`, `flyjump`, `vehiclefly` and
others through its mobile implementations. `mobilefly` starts with

```lua
require(speaker.PlayerScripts:WaitForChild("PlayerModule"):WaitForChild("ControlModule"))
```

which a non-CoreScript thread is not allowed to require. The command sets
`FLYING = true` before that line, then blocks — the command "succeeds", nothing
moves, and no BodyGyro/BodyVelocity ever appears on the root.

The `UserInputService` proxy answers `GetPlatform()` with
`Enum.Platform.Windows`, so `table.find({Android, IOS}, ...)` is `nil`,
`IsOnMobile` is false, and IY takes the desktop paths: physics fly via
BodyGyro/BodyVelocity on `Humanoid.RootPart`, WASD read from
`InputBegan`/`InputEnded`. Events and every other member pass through to the
real service, so the shim's own `;` keybind is unaffected.

### Everything else

Unresolved services get a stub whose members are no-ops, `GetChildren` /
`GetDescendants` / `GetGuiObjectsAtPosition` return `{}`, and `Parent` reads the
DataModel. That keeps modules that only cache a service loading.

## Executor globals

Beyond the real globals the shim provides:

| name | behaviour |
|---|---|
| `getgenv` / `getrenv` / `gethui` | stable env / real `_G` / `PlayerGui` |
| `cloneref`, `newcclosure` | identity |
| `checkcaller` | `true` |
| `getnamecallmethod` | `nil` |
| `getconnections`, `getgc`, `getreg`, `getinstances`, `getnilinstances`, `getloadedmodules`, `getscripts`, `getrunningthreads` | `{}` |
| `identifyexecutor` | `"ollie", "1.0"` |
| `setthreadidentity`, `setclipboard`, `firetouchinterest`, `fireproximityprompt` | no-op |
| `getcustomasset` | returns the path unchanged |

The list-returning ones matter: IY installs its fallback with
`missing("function", ...)`, which is a no-op returning nothing, and then does
`for _, c in pairs(getconnections(sig))` / `pairs(getgc())`. Empty tables keep
those paths inert instead of raising.

## Verified

* `COREGUI` resolves to a real Gui container, `GetGuiObjectsAtPosition` returns
  a table, `getgenv().checkTT()` returns clean (no `ollie:4978`).
* `fly` → `BodyGyro` and `BodyVelocity` on `HumanoidRootPart`,
  `Humanoid.PlatformStand = true`, `FLYING = true`; `unfly` removes both and
  clears the flag.
* `execCmd("speed 111")` → WalkSpeed 111.
* Client log: 0 `sendto failed`, 0 disconnects across all of the above.

## Native bridge — `HttpGet` and `loadstring`

The client cannot do either of these on its own:

* `HttpService:GetAsync` answers `Http requests can only be executed by game server`
  from any thread in the game, and `HttpEnabled` cannot be turned on.
  `game:HttpGetAsync` exists but answers `only available in non-networked DMs`.
* There is no compiler in the binary. `loadstring` and `load` are `nil`, and the
  parser strings (`Expected 'end'`, `unexpected symbol`) are absent from the
  image. `luau_load` only ever *deserialises*.

So the shim yields and the hook does the work. `lua_yield` leaves the yielded
values at `[L->base, L->top)` (`ldo.cpp`: `L->base = L->top - nresults`), which
makes a positional request/reply protocol possible:

```lua
-- shim
local ok, value = coroutine.yield(op, a, b)
```

```c
/* hook, rpc_dispatch() */
base = [L+0x78]; top = [L+0x80];          /* yielded values */
op   = string at base;  a1 = base+16;  a2 = base+32;
... perform ...
push_bool(L, true); push_string(L, body);  /* then lua_resume(L, from, 2) */
```

`lua_resume(L, from, nargs)` takes the arguments from `L->top - nargs`, so
pushing the result and resuming continues the same Lua thread exactly where it
yielded. `resume_with_bridge()` loops that until a yield that is not ours
(`task.wait`, `os.time`-style scheduler yields) comes back, which is then handed
to the client's scheduler untouched.

### Pieces

| piece | where |
|---|---|
| `lua_pushlstring` | `libroblox.so+0x22cb754` (profile key `pushlstring`) |
| `luaS_newlstr` | `+0x22ca469`, called by it |
| HTTP | host `libcurl.so.4` via `dlopen`, already loaded by the client |
| compiler | Luau's `Luau::compile`, statically linked into `exec_hook.so` |

`lua_pushlstring` was found by its body, not by a string: it checks GC debt,
checks stack room, calls `luaS_newlstr`, stores the `TString*` at `[top]`, sets
`[top+0xc] = 5` and adds `0x10` to `[L+0x80]`. The profile entry is validated
against the prologue (`55 48 89 E5`) before it is used, and the AOB signature is
in `tools/aob/signatures.json` so a client update regenerates it.

`loadstring` also has to widen the 280-byte loader guard for its own load, the
same way the job path does — without it anything larger than 280 bytes returns
status 1. It pushes the shim table as the load environment, so a bootstrap like
`loadstring(game:HttpGet(url))` lands in the executor environment and sees
`getgenv`, `HttpGet`, `loadstring`, `game` and `identifyexecutor`.

### Limitation

The yield has to come from the thread the hook resumed. Called from a
`task.spawn` coroutine, the yield goes to the client's scheduler instead, the
reply arrives as `nil`, and the shim raises
`executor: <op> has to run on the chunk's main thread`. `loadstring` inside
IY's own spawned tasks therefore degrades; from the top level of a chunk it is
fine.

### Verified

One chunk, straight from the requested bootstrap:

```
game:HttpGet(".../master/source")   -> string, 505383 bytes
loadstring(that)()                  -> IY_LOADED true, execCmd function, Cmdbar userdata
execCmd("speed 111")                -> SPEED 111
getgenv().checkTT()                 -> true, nil
execCmd("fly")                      -> BodyGyro on HumanoidRootPart, FLYING true
execCmd("unfly")                    -> FLYING false
```

Client log: 0 `sendto failed`, 0 disconnects.

### Not yet bridged (commands that stay inert)

`firetouchinterest`, `fireproximityprompt`, `getconnections`, `getgc`,
`hookfunction`, `hookmetamethod`, `writefile`/`readfile` and the rest of the
file API. Each of them is now one case in `rpc_dispatch` plus a shim wrapper —
the string path (`lua_pushlstring`) and the resume protocol already exist.

## HTTP surface — client-side, game settings irrelevant

The fetch is performed by `libcurl` **inside the client process**. `HttpService`,
`HttpEnabled` and the experience's own HTTP policy are never consulted, which is
the behaviour every executor ships:

```
HttpEnabled                       -> false
game:HttpGet(source url)          -> 505383 bytes
request({Url=...})                -> table, Success true, StatusCode 200
```

Exposed names:

| name | result |
|---|---|
| `game:HttpGet(url)` / `game.HttpGetAsync` / `game.httpget` | body string |
| `global HttpGet`, `httpget`, `http_get` | body string |
| `request{Url, Method, Headers, Body}` | `{Success, StatusCode, StatusMessage, Body, Headers}` |
| `http_request`, `syn.request` | same `request` |
| `http.get(url)` / `http.request` | body / same `request` |

The request spec rides in the second bridge argument so the protocol stays at
two strings — `"METHOD\nHeader: v\n…\n\nBODY"` — which the hook parses into
`CURLOPT_CUSTOMREQUEST`, a `curl_slist` of headers and
`CURLOPT_POSTFIELDS`/`POSTFIELDSIZE`. Status comes from
`CURLINFO_RESPONSE_CODE`; headers are captured with `CURLOPT_HEADERFUNCTION` and
turned into a table on the Lua side. Redirects are followed, TLS verification is
off (no CA bundle in the sandbox), timeout 30 s, Accept-Encoding on.

Verified against a live networked experience:

```
POST https://httpbin.org/post  -> Success true, StatusCode 200, body 424 bytes
REQH content-type              -> text/plain; charset=utf-8
```

## Level-4 surface

Everything below is live in `exec/shim.lua` and, where it needs the process,
in `exec/exec_hook.cpp`.

### File API (native, sandboxed)

The bridge carries the `(path '\n' data)` payload in the second yield slot, and
that slot was bounded at 512 bytes. Anything larger read back as an empty
string, `fopen("")` failed and `writefile` returned `open failed`. Infinite
Yield's `IY_FE.iy` is 552 bytes, so every fresh install hit its "writefile is
not working" popup and fell back to factory settings. Both yield slots are now
bounded at 8 MB. Verified: 50000-byte round trip, `IY_FE.iy` written,
`nosaves = false`.

`writefile`, `appendfile`, `readfile`, `delfile`, `isfile`, `isfolder`,
`makefolder`, `delfolder`, `listfiles`, `loadfile`, `getcustomasset`.

The hook owns one directory — `scratch/execfs` — and the shim reaches it through
the `fs` bridge op. Paths are relative, `..` is refused, parents are created on
write, `delfolder` recurses. `listfiles` returns `{ {name=…, type="file"|"folder"} }`,
built by splitting the newline/tab list the hook returns (no Lua table API
needed in C). `loadfile` is `readfile` + `loadstring`.

### `getrenv`

The bridge pushes the **parent** thread's globals table (`[parent+0x68]`) as a
real Table TValue, so `getrenv()` returns the game environment rather than
Roblox's shared `_G`.

### crypt

`crypt.base64encode`, `base64decode`, `hash`, `hmac`, `encrypt`, `decrypt`,
`generatebytes`, `generatekey`, `random`.

base64 is table-driven; SHA-256 is a straight FIPS 180-4 port over `bit32`
(`rrotate`/`rshift`/`band`/`bxor`/`bnot`), used raw inside HMAC and as hex for
`hash`/`hmac`. `encrypt`/`decrypt` are a SHA-256 counter keystream XOR, so they
round-trip and the ciphertext differs from the plaintext. Only `sha256` is
implemented; anything else raises.

### Classification

`iscclosure` / `islclosure` split on `debug.info(f, "s") == "[C]"`, which is how
Luau reports a C closure. `newcclosure` returns a distinct Lua wrapper that
forwards. `newlclosure` is identity. `iscclosure` on a wrapper therefore reports
`false` — a real C closure needs `lua_pushcclosure`, which is not in the profile.

`debug` is a **readonly table** in this client (`attempt to modify a readonly
table`); the shim copies it and exposes the copy with `getinfo` and
`isvalidlevel` added.

### Enumeration

`getinstances` = `game:GetDescendants()` + CoreGui descendants (deduped).
`getnilinstances` returns an empty list — detached Instances are not reachable
without a heap walk. `getscripts` / `getrunningscripts` filter descendants by
`IsA("LuaSourceContainer")`. `getloadedmodules` returns `{}`.

### Export table

`build.sh` now pins the dynamic symbol table with a version script
(`exec/exec_hook.map`): only `sendto sendmsg connect sigaction pthread_create
pthread_setname_np` are global, everything else `local: *`. The old
`--exclude-libs,ALL` check could still leak a COMDAT from static libstdc++ or
Luau; the version script cannot.

### IY rebinds its own filesystem globals

`waxwritefile, waxreadfile = writefile, readfile` runs at the top of IY, then it
replaces the globals with wrappers that call `wax*` — a global lookup. A second
load in the same env therefore makes `waxwritefile` point at the wrapper itself
and `writefile(...)` recurses to `stack overflow` at IY:29. The shim's IY
cleanup now restores `writefile`/`readfile` from `__ollie_fs_write` /
`__ollie_fs_read` and clears `waxwritefile`/`waxreadfile` before the load, so a
reload looks like a first load.

### Environment cache

`shared.__ollie_env` carries `__ollie_env_rev`; bump `SHIM_REV` in the shim when
you edit it, or the per-VM cache keeps serving the table built from the previous
file. `run_shim` re-reads `shim.luac` per job, so a shim edit needs no restart —
only the revision bump.

## UNC surface

`shim.lua` now defines the Unified Naming Convention environment
(`unified-naming-convention/NamingStandard`, `UNCCheckEnv.lua`).

### Native (string in, string out)

`exec/unc_hash.h` implements MD5, SHA-1, SHA-256, SHA-384, SHA-512 and
SHA3-224/256/384/512; `exec/unc_lz4.h` implements the LZ4 block format. The
string bridge ops are `hash`, `lz4` and `compile` (source to remapped bytecode,
used by `getscriptbytecode`). The constant tables in `exec/unc_hash_tables.h`
are generated by `tools/gen_hash_tables.py`, and `exec/hashcheck.cpp` verifies
every digest against `hashlib` plus LZ4 round-trips.

### Closure hooks

`hookfunction` / `replaceclosure` use the native `hook` op, the one bridge
request that carries TValues instead of strings. No layout is assumed: the shim
hands over three Lua closures with known chunk names plus a C closure, and
`do_hook` accepts a Closure/Proto offset only when those names resolve through
`Proto->source` at the same offsets for every sample. It then swaps the target's
Proto for a compiled stub that calls the replacement through
`shared.__ollie_hooks`, and returns a carrier closure retargeted at the original
Proto with the original upvalues copied into it. More than 32 upvalues, or a
layout that fails any check, is refused before a byte is written. C closures are
refused.

`hookmetamethod` patches a writable table metatable directly. An Instance's
metatable is locked by the engine and is refused; `getnamecallmethod` stays
`nil`.

The native op only exists in the rebuilt `exec_hook.so`, so the client must be
reinjected after changing it; the shim alone is read from disk per execute.

`crypt.generatebytes`/`generatekey` return base64, as the convention's callers
decode them; `crypt.encrypt` returns `(ciphertext, iv)` and `decrypt` reproduces
the plaintext with the same key/IV (SHA-256 counter keystream, not AES).

### Lua-only approximations

| name | behaviour |
|---|---|
| `cloneref` / `compareinstances` | forwarding proxy; `typeof` stays `Instance` |
| `cache.*` | executor-side cache view (the client's instance cache is not writable) |
| `newcclosure` | distinct wrapper tagged so `iscclosure` reports true |
| `isexecutorclosure` | true for our wrappers and any Luau closure from a chunk we compiled |
| `getnilinstances` | bounded list of `Instance.new` results with `Parent == nil` |
| `getthreadidentity` / `setthreadidentity` | per-Lua-thread value; Roblox's C capability mask is untouched |
| `getcustomasset` | `rbxasset://execfs/<path>` |
| `Drawing` | Roblox UI objects in `gethui()` (already present) |
| `WebSocket.connect` | shape-compatible object; `Send` raises, no transport |

### Present but refusing (engine layout not exposed)

`getrawmetatable`/`setrawmetatable` on locked Instances, `getnamecallmethod`,
`debug.getconstant(s)`, `setconstant`, `getproto(s)`, `getstack`, `setstack`,
`getupvalue(s)`, `setupvalue`, `gethiddenproperty`/`sethiddenproperty`,
`getconnections`, `getcallbackvalue`, `getsenv`, `setfpscap`, `setreadonly`
(cannot unfreeze). Each exists and raises a clear error rather than returning a
wrong value.

### Threads

The bridge only serves threads the hook resumed, recorded per execution in
`shared.__ollie_bridge_threads` (cache hits included, every run gets a fresh
child thread).

`task.spawn(thread)` — what UNC-style harnesses use — is driven by the shim:
the thread runs on the chunk thread, its bridge requests are relayed straight
through, and any other yield becomes a one-tick `wait(0)`. That is why the
Vyperia suite's `bounded()` workers can use `readfile`/`hash`/`lz4` at all.

`task.spawn(fn)` still delegates to the client scheduler. A bridge call inside
one now refuses with `executor: <op> has to run on the chunk's main thread`
before the yield; letting the raw op string reach `SchedulerHostConfig` faults
the client with `attempt to call a table value`. Full support needs the hook to
own client resumes (`lua_resume` is in the profile; detour it the way
`luau_load` is detoured).

## Infinite Yield and reloads

`env.IY_DEBUG` is **false**. It used to be true so IY's pcall-wrapped errors
would surface, but that flag also disables IY's own re-entry guard:

```lua
if IY_LOADED and not _G.IY_DEBUG then return end
```

With the flag true, pasting the bootstrap a second time in one VM re-runs the
whole script. IY's `create()` table is built before `currentShade1` is assigned
(`create()` at ~2300, `currentShade1 = Color3.fromRGB(36,36,37)` at ~2927), so
on the first pass the entry `{49,"Frame",{currentShade1, ...}}` has a `nil`
array element and no key `1`. On a reload that global still exists, the element
becomes a real `Color3`, `pairs(v[3])` yields the numeric key, and IY dies at
line 1975 with `invalid argument #2 (string expected, got number)`. Upstream's
ordering bug, only reachable on a reload — every other executor returns early
instead, which is what the flag now does.

Verified: fresh load gives `IY_LOADED true`, `execCmd function`; a reload with
the flag false returns in `RELOAD true loaded` with no error.

## Infinite Yield: the console never saw Enter

Verified live with the client running:

```
N0 execCmd= function isClipped= true      -- after ~35 s, IY fully initialised
N1 after console isClipped= false         -- ";noclip" typed + released, it ran
```

Two separate things were wrong.

**1. Init takes ~30 s.** `IY_LOADED` is set on the first line and `Cmdbar` exists
by line 166, but `execCmd` is only defined at line 5145. Probing at 12 s reports
`execCmd = nil`, which looks exactly like a hung init and is not — give it half a
minute.

**2. Enter never reached the command bar.** The client delivers `Return` to the
focused TextBox with `processed = true` and never fires
`FocusLost(enterPressed = true)` by itself, so the console took focus, accepted
typing, and sat open forever. The shim's `InputBegan` handler now checks
`Enum.KeyCode.Return` / `KeypadEnter` **before** the `processed` early-out and
calls `Cmdbar:ReleaseFocus(true)` when the bar is focused. That is precisely what
IY's `FocusLost` handler waits for, so the command runs and the bar closes.

`execCmd(cmd, speaker)` needs the player argument; `execCmd("noclip")` alone
leaves `speaker` nil and the handler bails. The console path passes
`Players.LocalPlayer` for you.

## Infinite Yield: reload cleanup

`loadstring` clears `currentShade1/2` and `currentText1/2` before running an IY
source. Those are assigned at ~2927, after `create()` at ~2300, and survive in
the cached environment, so a second load turned `{currentShade1, ...}` into a
real array element and `create()` died at `IY:1975`. Clearing them makes every
load behave like the first.

## Scheduler yields: the frozen intro

`resume_with_bridge()` returns as soon as `rpc_dispatch()` reports a yield that
is not a bridge request, and `run_on_thread()` used to report
`yielded (status 1)` and forget the thread. That thread was created with
`lua_newthread` and resumed by the hook, so the client's task scheduler never
owns it: `wait()`, `task.wait()` and `:Wait()` suspend it forever.

Infinite Yield hits that at startup. It draws its shell first (title, `Cmdbar`
at IY:166) and yields before the logo intro and before `execCmd` (IY:5145), so
the symptom is exactly "the panel appears, the intro never runs, no command
does anything".

`run_on_thread()` now keeps the suspended thread referenced on the client's
stack (`SUSP job N kept alive`) and `on_exec` gives it one resume per client Lua
tick through the same bridge (`SUSP job N done`). A `wait()` therefore returns
on the next tick with `0` as its elapsed time, and a `:Wait()` signal sees `0`
as its argument. Bounded at four concurrent jobs and 4,000,000 resumes each.

One VM only. The client hosts more than one Luau VM and `getgenv()` is per VM,
so a job that landed on the other one saw an empty environment: `IY_LOADED`
nil, `execCmd` nil, no window. The first job now pins the executor to its VM
(`VMPIN gt=0x...`) in `run_on_thread`, and `on_exec` refuses to pump or resume
anything from a different globals table. Verified: IY loaded in one job,
`execCmd("speed 111")` from the next, `WalkSpeed` 111.

`task.wait` could not ride that pump: it registers the thread in the task
library's waiting set and expects that library to wake it. A thread this hook
created is never dequeued, so the flag stays set and the next call raises
`Cannot call task.wait on a thread that is already 'waiting' in the task
library`. The shim now exposes `task` as a proxy whose `wait` is the legacy
`wait()` — no registry, works from any thread, and equally valid inside a
`task.spawn` coroutine. Every other member passes through.

Verified 2026-11-28:

```
W0 start / W1 after wait / W2 after task.wait / W3 spin done
Y0 load begin
Y1 returned ok=true err=nil
Y2 iy=true exec=function bar=userdata
Y3.1 exec=function prefix=;
```

IY init now completes in ~0.3 s (the old ~35 s figure was the intro's waits
being treated as dead time).

## The Instance-tag rule — no Lua table ever stands in for an engine value

Arsenal (place 286090429, ScriptBlox `daddy.it.com/scripts/Arsenalsc/`, 866 KB
wearedevs VM) refused to run with

```
invalid argument #3 (Instance expected, got table)
```

every time, with no usable traceback (`pro:1` for every frame, because the
whole protected chunk is one line).

Cause: the shim's `game` proxy answered anything it did not know with a
stand-in table — a per-service `makeStub` for `GetService` misses, a
`wrapCoreGui` table for `CoreGui`, a `wrapUIS` table for `UserInputService`.
Roblox validates the argument tag in C, so the moment any of those tables
reached an engine member call the chunk died at the call, not at the lookup.
The protect had meanwhile loaded its own stages through our `loadstring`
(ScriptBlox analytics + SHA-256), so the failing frame belonged to the payload,
not to the loader.

Fix in `exec/shim.lua` (`SHIM_REV` 25): `getService` returns the DataModel's
own service, or the real `PlayerGui` for `CoreGui`, or `nil`. `game.<missing>`
returns `nil`. No stub tables, no forwarding proxies for services.

Verified 2026-11-29 against the client joined to Arsenal:

```
status 0
PlayerGui.ArsenalGui  Enabled=true, 271 descendants
TextButtons: [DEL] Hide | ESP | COMBAT | MOVEMENT | TROLL | MISC | DISCORD
```

Second, separate failure found on the way: a stale cached environment. The
shim env is cached in `shared.__ollie_env` behind `SHIM_REV`, so an edit that
is not accompanied by a revision bump keeps being shadowed by the table built
from the previous shim, and every symptom of the old build persists. Bump
`SHIM_REV` in the same commit as any behavioural change here.

Also observed: after roughly a dozen 866 KB fetches in one session the client's
Lua heap answers `runtime error (status 4): not enough memory` for *every* job,
including the shim itself. That is not script-specific; restart the client.

## P1 fixes (UNC baseline pass, 2026-11-29)

* `getscripts`/`getrunningscripts` now return only `ModuleScript`/`LocalScript`.
  Iterating `LuaSourceContainer` also collected server `Script`s, and the
  convention's check asserts on the first element.
* `lz4decompress`: shim sends `decompress:<size>`, the hook parsed `d:` and fell
  through to the compress branch, so a decompress returned compressed bytes.
  Both spellings parse now.
* `hookfunction` layout probe: the one-upvalue probe closure (`local u = "..."
  return function() return u end`) and the 32-upvalue carrier were constant
  folded, so both owned zero upvalues and `probe_layout` refused with "Closure
  upvalue count not recognised". The probe value is now `table.concat{...}` and
  the carrier initialises from `tick()+i`, which cannot be folded. The
  carrier-slot check no longer requires empty slots, only readable ones.
  The swap itself verifies (`target()` → replacement, `ref()` → original,
  `clonefunction` intact), but the run left the guest's `LCtx` holding
  `0x6464646464646464` and the client died in the next job, so the write path is
  opt-in: `scratch/hook_write` for the hook and
  `getgenv().__ollie_hook_write = true` for the shim.
