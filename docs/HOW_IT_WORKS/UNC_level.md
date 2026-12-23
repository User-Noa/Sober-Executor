# UNC baseline and the level-6 target

Measured 2026-11-29 on the Sober client joined to Arsenal (place 286090429),
hook preloaded, `gate_mode = 2`.

## What "level" means here

Two scales:

* **Thread identity** (the original meaning): Roblox's own docs define exploit
  levels as the identity a script runs at, "most exploits run their scripts in
  Level 6". This executor reports `getthreadidentity() == 8`, so identity is not
  a gap.
* **UNC/sUNC coverage** (what products advertise today): no official table
  exists; observed bands put a "level 6" product around 85-90% UNC (Lunar was
  announced as "level 6 with 86% UNC"), while 100% sUNC is the current top-end
  claim (Krnl, Rosemary, Pluto). This is the number that actually gates scripts.

Target for "at least level 6": UNC ≥ 85% **and** the meta/closure functions
(`getrawmetatable`, `hookmetamethod`, `hookfunction`, `getconnections`,
`getscriptbytecode`) present.

## Numbers

`UNCCheckEnv.lua` (unified-naming-convention/NamingStandard, 106 tests, 83 of
which carry a callback and therefore count).

| run | after P1 | after P2 | after P3 (constants) |
|---|---|---|---|
| stock script | 39/83 = 47% | 39/83 = 47% | 39/83 = 47% (unchanged) |
| main-thread variant | 53/82 = 65% | 60/82 = 73% | **63/82 = 77%** |

Stock did not move with P2/P3 because every new call (`mt`, upvalue access) is a
bridge op, and the bridge only answers the thread the hook resumed. A hub that
calls `getrawmetatable` inside `task.spawn` still gets the refusal. This is why
PLAN item 11 (thread ownership) gates the headline number.

The gap between the two is not API coverage, it is the bridge: an RPC
op (`http`, `fs`, `hash`, `lz4`, `loadstring`, `compile`) can only yield from
the thread the hook resumed. Every UNC test runs inside `task.spawn`, so from a
spawned coroutine those ops answer `nil` and the test fails. PLAN item 2
(thread creation) is therefore the single largest structural item, worth more
than the whole debug layer.

`setfpscap` passed in both runs where it completed (131fps @60, 270fps @0).

## Fail classes after P1

29 counted failures, grouped by what closes them:

| class | tests | needs |
|---|---|---|
| place artifact: Arsenal's rig has no `Character.Animate` | 4 | nothing in the executor; would pass on a normal place |
| `CoreGui.RobloxGui` unreachable (CoreGui is the PlayerGui stand-in) | 1 | real CoreGui access (P2) |
| `hookfunction` disabled by flag | 1 | finish the Proto-swap write without corrupting LCtx |
| `debug.*` (constants, protos, stack, upvalues) | 10 | Closure/Proto walking (P3) |
| Instance metatable (`getrawmetatable`, `setrawmetatable`, `hookmetamethod`, `getnamecallmethod`, `setreadonly`) | 5 | the metatable/`LCtx` layer (P2) |
| instance cache (`cache.invalidate/replace`, `cloneref`, `compareinstances`) | 3 | engine-side reference clone (P2) |
| connections and hidden properties (`getconnections`, `gethiddenproperty`, `sethiddenproperty`, `isscriptable`, `setscriptable`, `getcallbackvalue`) | 5 | reflection + signal internals (P4) |

## P1 changes shipped

* `getscripts` / `getrunningscripts`: filter to `ModuleScript`/`LocalScript`.
  A plain `Script` in the tree made the check fail on the first element.
* `lz4decompress`: the shim sends `decompress:<size>`, the hook parsed `d:` and
  silently re-compressed, so the round trip returned garbage. Both spellings are
  accepted now.
* `hookfunction` probe closures: the one-upvalue probe and the 32-upvalue
  carrier were constant-folded by this compiler, so they owned zero upvalues and
  the C layout probe refused every hook. Both are built from runtime
  expressions now, and the carrier-slot check no longer requires empty slots.
  The write path itself works (`target()` → replacement, `ref()` → original)
  but left the guest's `LCtx` holding `0x6464646464646464` and the client died in
  the following job, so it is opt-in behind `scratch/hook_write` +
  `getgenv().__ollie_hook_write = true` until that corruption is found.

## Notes on measurement

* The suite must run inline to measure API coverage, and the summary block has
  to sit after the tests: the stock file reports via `task.defer`, which reads
  `running == 0` before anything ran.
* A corrupting `hookfunction` run poisons later tests in the same VM (the
  `lz4decompress` failure disappeared after the write path was disabled), so
  numbers taken from such a session are not trustworthy.
* After roughly a dozen 866 KB fetches in one session the client answers
  `status 4: not enough memory` for every job, including the shim. Restart.

## P2/P3 pass: the layouts this build actually uses

Everything below was read out of the live guest with the hook's `mem` op
(`scratch/memapi`), not taken from the Luau snapshot in `/tmp/opencode/luau`,
which does not describe the shipping structs.

Objects are 8-byte aligned; the GC header is `marked @0x00, tt @0x01,
memcat @0x02`. Tags match the TValue tags: string 5, table 6, function 7,
userdata 8, upvalue 11.

LuaTable (48 bytes):

| field | offset | evidence |
|---|---|---|
| readonly | 0x05 | `table.freeze` sets it; clearing it makes `t.x = 1` succeed. Byte 0x03 (0xff on freeze) also changes but clearing it does **not** lift the guard |
| lsizenode | 0x04 | 1/4/8-key tables read 0/2/3 |
| nodemask8 | 0x07 | 0/3/7 |
| sizearray | 0x08 | int |
| metatable | 0x10 | equals `M.ptr(mt)` for `setmetatable({}, mt)` |
| node | 0x28 | node array; key TValue at +0x10, `key.tt` bitfield at +0x1c (low 4 bits), value TValue at +0x00 |

Closure (Lua):

| field | offset | evidence |
|---|---|---|
| nupvalues | 0x04 | 0/1 for the probe closures |
| Proto | 0x18 | differs per closure, source name resolves through it |
| uprefs | 0x20 | TValue[i], 16 bytes each |
| isC | 0x06 | 0 for Lua closures, 1 for `print` |

TValue is 16 bytes: value @0x00, extra @0x08, tag @0x0c.
TString: len @0x14 (int), data @0x18.
Open upvalues are tagged `LUA_TUPVAL` (11) with `value.gc = UpVal*`;
`UpVal.v` is at +0x08, `UpVal.u` (the closed value) at +0x10, and
`upisopen` is `v != &u`.

## P2/P3 delivered

Fully passing now (7 tests that failed before):

```
getrawmetatable   returns the real metatable through the __metatable lock
setrawmetatable   swaps it (returns the object, per the convention)
hookmetamethod    finds the node by key, installs the replacement, returns the
                  original TValue — the UNC test's ref() calls the old function
setreadonly       clears byte 0x05, so a frozen table is writable again
debug.getupvalue  resolves open (UpVal) and closed upvalues
debug.getupvalues walks the closure's uprefs
debug.setupvalue  writes through the same indirection
```

Hook side lives in `exec_hook.cpp` op `mt`; the Lua surface in `exec/shim.lua`
(`SHIM_REV` 34). `getnamecallmethod` is still fake: it needs the calling
thread's `namecall` string, which is a `lua_State` field this build does not
expose yet.

## Constants (P3, added 2026-11-29)

Proto layout read from live memory: constants array at **+0x70**, length at
**+0xb8**, source string at **+0x40**, code at **+0x08**. `debug.getconstant`,
`debug.getconstants` and `debug.setconstant` pass. This build keeps closure and
proto references inside that array, so the shim filters anything that is not a
string/number/boolean to nil, which is exactly what the convention's callers
expect (constant slot 2 reads as nil, slot 3 is the next literal).

`debug.getstack` / `debug.setstack` were implemented and then **removed**: the
CallInfo array is contiguous (`base_ci`/`end_ci`, element size derived as 48
bytes), the register file was located correctly, but the frame search upward
through the yield path faulted the client (`FAULT sig=11 ... guest+0x12579ffce`
on arrival). They now refuse. `getproto`/`getprotos` need closure creation,
which the hook cannot do yet.

## Still open after P2/P3

| tests | item |
|---|---|
| 2 | `getproto`/`getprotos` — needs a Closure built around a Proto inside the engine |
| 2 | `getstack`/`setstack` — CallInfo walk faulted; needs the suspended-frame layout |
| 5 | `getconnections`, `gethiddenproperty`, `sethiddenproperty`, `isscriptable`/`setscriptable`, `getcallbackvalue` |
| 3 | `cloneref`/`compareinstances`/`cache.*` — needs an engine-side reference clone |
| 4 | place artifact: Arsenal's rig has no `Character.Animate` |
| 1 | `getscriptclosure` needs a real `CoreGui.RobloxGui` |
| 1 | `hookfunction` still opt-in (the write path corrupts `LCtx`) |
| 1 | `getnamecallmethod` |

## P4 investigation (2026-11-29): negative result, nothing shipped

`getconnections`, `gethiddenproperty`/`sethiddenproperty`,
`isscriptable`/`setscriptable` and `getcallbackvalue` all sit behind engine
internals, not Lua-visible state. Two probes were run with the `mem` op before
writing any executor code, and both came back empty, which is why P4 has no
partial implementation:

**Signal connections.** `Instance.new("BindableEvent").Event:Connect(fn)`, then
`M.ptr(signal)` (userdata, tag 8) and a search for the Lua closure pointer at
`0x00-0x60` of the userdata and one level into each pointer field (0x100-0x200
window):

```
D sig 0x7f099dd6a280 thread 0x7f099f3e9e00 fn 0x7f09a2b47f80
D direct fn no
D direct co no
D field 0x28 0x00007f09a2b47f01 fn@167   <- string page, false positive
```

The callback is not stored as a raw Lua closure next to the signal; the
connection list holds it behind a C++ `LuaConnection` wrapper (thread + registry
reference). Finding it needs the `RBX::Signals::Signal` layout, which is not
mapped yet.

**Callback properties.** `BindableFunction.OnInvoke = fn`, same search over the
instance userdata and one level in:

```
E bf 0x7f099f720220 needle 0006729f097f0000
E direct no
```

Also empty: the callback lives inside the bound-function object, not as a
TValue we can match.

**Hidden properties.** `Fire.size_xml`, `BasePart.Transparency` scriptability and
friends come from the Reflection property descriptor table
(`Reflection::PropertyDescriptor`), keyed by class. Nothing in the Lua-visible
Instance surface reaches it, so `gethiddenproperty`/`setscriptable` need that
table resolved by AOB before they can be written.

Next pass needs, in order:

1. AOB for the class descriptor / property descriptor registry, then walk from
   the Instance's C++ object to the descriptor by name.
2. The `Signals::Signal` connection list layout (thread pointer + callback
   reference), validated by connecting a known function and reading it back.
3. Then `getconnections` (Fire/Defer/Disable/Enable built on the thread), and
   `getcallbackvalue` on the bound-function object.

Until then these stay as the current refusals/no-ops rather than a memory walk
that can fault the client.

## P5: thread ownership + prototypes + hookfunction (2026-11-29)

Numbers after P5, same client/place/`gate_mode = 2`:

| run | before P5 | after P5 |
|---|---|---|
| stock script | 39/83 = 47% | **68/83 = 82%** |
| main-thread variant | 63/82 = 77% | **67/82 = 82%** |

Stock and inline now agree: the 14-test gap P2 closed on paper is actually
closed at runtime.

### 1. Thread ownership — `lua_resume` detour (the headline item)

`lua_resume` is the funnel every coroutine resume passes through, ours and the
client scheduler's alike. The entry is patched once at boot with a 16-byte
indirect jump (`FF 25`), stealing exactly the prologue up to the `rel32 call`:

```
55 | 48 89 E5 | 41 57 | 41 56 | 53 | 50 | 41 89 D6 | 48 89 FB   (16 bytes)
```

`on_resume()` calls the original; when the resume comes back `LUA_YIELD` and the
yield is marked as ours, it runs `rpc_dispatch` and resumes the same thread with
the reply — the same protocol `resume_with_bridge` uses for the hook's own
thread, only at the scheduler's call site. A resume that yields anything else is
returned untouched, so `task.wait`/`:Wait()` keep working.

The page swap is installed with a new helper, `install_jump()`: the memfd page
copy already contains the patch *before* it is mapped executable, so no thread
can execute a half-written prologue on a hot entry.

**Yield marker.** The shim now appends a fourth value, `"ollie.bridge"`, to every
bridge yield (pack/unpack, because `f(a, ..., b)` puts the fixed arguments
first this build). `on_resume` requires it at `L->top-16` — the last value,
since op arity varies — so a yield the game itself produces is never eaten.

Verified: `writefile`/`readfile`, `crypt.hash`, `lz4compress`, `request`,
`getrawmetatable`, `debug.*` and `loadstring` all work inside `task.spawn`.
Client alive through repeated full stock UNC runs.

### 2. `debug.getproto` / `debug.getprotos`

Proto layout added to the table below. A nested Proto is only used when the
parent's nested-Proto table validates: **`p` array at +0x10, `sizep` at +0xb4**,
and every entry must share the parent's `source` TString. The closure is built
around a carrier compiled with 32 spare upvalue slots; the parent's uprefs are
copied raw (tag 11 entries stay alive through the tag), the carrier's Proto is
retargeted, and the frame size is checked against the nested Proto's before
anything is written. `debug.getproto(f, i, true)` returns `{closure}`,
`debug.getproto(f, i)` the closure itself (the convention's callers call it).

A brute-force scan for the array was tried first and crashed the client; the
measured offsets with source validation are stable across runs.

### 3. `hookfunction` unlocked

The Proto swap was already correct; the corruption came from the closure's
**cached frame size**. The closure keeps one byte at **+0x03** whose value equals
the Proto's **maxstacksize at +0x03**; after retargeting the closure at the
stub's Proto its cached size must become the stub's, or the stub's frame runs
past `ci->top` and the next job dies. `probe_layout` now finds that pair by
requiring `closure[co] == proto[po]` on all three probe closures, and `do_hook`
writes the stub's size into the target (and the original's into the carrier).
Verified: `test()` -> replacement, `ref()` -> original, `clonefunction` intact,
200-hook stress loop, and a full UNC run, with the opt-in flag removed.

### 4. `getnamecallmethod`

The real `Instance` metatable has exactly four keys on this build
(`__tostring`, `__type`, `__index`, `__newindex`) — **there is no `__namecall`
entry**: namecall is native. `game` in the shim is a table, so the method name is
available as the `__index` key: `hookmetamethod(game, "__namecall", fn)` installs
an index layer that records the key, calls `fn` with the `(self, ...)` namecall
convention, and returns a reference that performs the lookup and calls the
method. `getnamecallmethod()` returns the recorded key while the wrapper runs.

### 5. Userdata metatables

`mt.get` / `mt.hookmm` accept a userdata: a candidate pointer in the object
header is accepted **only when it validates as a LuaTable** (sized node array,
readable node slot, sane `readonly` byte), and a miss returns nil instead of
handing the VM a bogus table (which faulted inside the VM's own lookup).
`mt.delmm` stores nil into a metamethod slot.

### Layouts added (read from live memory)

| object | field | offset | evidence |
|---|---|---|---|
| Closure | stacksize (cached frame size) | 0x03 | equals Proto +0x03 for the same closure; validated across three probe closures |
| Proto | nested-Proto array (`Proto**`) | 0x10 | two entries, each sharing the parent's `source` |
| Proto | `sizep` | 0xb4 | 2 for a two-proto parent, 0 for a leaf |
| Proto | maxstacksize | 0x03 | matches the closure's cached size |
| Udata | payload length | 0x04 | 0x10 for an Instance, 0x28 for a signal |
| Udata | payload | 0x10 | `shared_ptr`-shaped for Instances |
| CallInfo | previous | 48-byte stride from `L->ci` | contiguous array, `base_ci..end_ci` = 15 entries |
| CallInfo | func / base / top | 0x08 / 0x10 / 0x18 | base = func + 16; register i at base + i*16 |

### Still refusing, and why

| tests | item | blocker |
|---|---|---|
| 2 | `debug.getstack` / `setstack` | The suite is compiled at O1; `local _ = "a" .. "b"` is folded away, so the caller's register file never holds `"ab"`. At O0 both pass, but O0 changes the constant ordering that `debug.getconstant(s)` asserts (net -1), so the optimizer stays on and both refuse. |
| 3 | `cloneref` / `compareinstances` / `cache.invalidate` | A second wrapper for one Instance needs a fresh Udata allocated inside the engine (`lua_newuserdata` / the instance push helper) — not resolved yet. A Lua proxy is rejected by engine calls. |
| 1 | `getconnections` | The signal userdata's class metatable is **not** in the Udata header (`getrawmetatable(signal)` -> nil); the engine keeps it in its own registry, so the `__index` layer cannot be installed from the header alone. |
| 5 | `gethiddenproperty` / `sethiddenproperty` / `setscriptable` / `getcallbackvalue` / `isscriptable` | Reflection property descriptors + bound-function internals (P4), unchanged. |
| 5 | `loadstring`, `getscriptbytecode`, `getscripthash`, `getsenv`, `getscriptclosure` | Place artifact (Arsenal's rig has no `Character.Animate`) and the `CoreGui` stand-in. |

## Post-update build 13370089 (2026-12-18)

Profile regenerated with `python3 tools/aob/aob_dump.py` after Roblox client
update. All ten VM anchors plus six capability-gate anchors resolve from AOB;
struct extraction for `lua_State` is valid. On the home place (not joined to
Arsenal), `UNCCheckEnv.lua` reports **67/83 = 81%** with `gate_mode = 2`; the
offset regressions fixed this pass were `debug.getconstant(s)`,
`debug.setconstant`, `debug.getproto(s)`, `getrawmetatable`,
`hookmetamethod`, `getnamecallmethod`, and `setrawmetatable`; remaining
failures are the pre-existing P5 list (stack test O1 folding, clone/cache,
getconnections, hidden/scriptable/callback reflection, script artifacts) plus
home-place `getloadedmodules`. Live gates `gate-client-runs`,
`gate-execute`, `gate-marker`, `gate-mcp` all pass.
