# Roblox capability sandbox (build 00ce2627)

Findings from the Infinite Yield bring-up. This is the blocker that stops
externally injected bytecode from touching Instances.

## Symptom

A chunk can use `print`, tables, closures, metatables, `task.spawn` and
`task.wait`. The first Instance access fails:

```
The current thread cannot read 'LocalPlayer' (lacking capability Players)
```

Or, for `game:GetService("Players")`, silently returns `nil`.

## Where it is raised

`libroblox.so+0x33a3fa4` is the formatter:

```
The current thread cannot {} '{}' ({} {})        @ 0x4e6070
```

It maps a 64-bit mask to a capability name (0x33a3bd0) and never returns: it
raises a Lua error. The format string receives (verb, instance name,
"lacking capability", capability name).

Capability bits (from the name table at 0x33a3bd0):

| bit | name | bit | name |
|-----|------|-----|------|
| 0x11 | LoadString | 0x1a | CSG |
| 0x12 | ScriptGlobals | 0x1b | Chat |
| 0x13 | CreateInstances | 0x1c | Animation |
| 0x14 | Basic | 0x1d | AvatarAppearance |
| 0x15 | Audio | 0x1f | Input |
| 0x16 | DataStore | 0x20 | RemoteEvent |
| 0x17 | Network | 0x21 | LegacySound |
| 0x18 | Physics | **0x22** | **Players** |
| 0x19 | UI | 0x23 | CapabilityControl |

`Players.LocalPlayer` needs bit `0x22` (`0x400000000`), which is exactly the
mask the formatter reported.

## Gate functions

* `0x243019a(ctx, required_mask, flag)` — per-Instance gate. Reads the
  Instance's mask from `0x18(ctx)+0x190`, builds the message, and tail-jumps
  to the formatter at `0x243023b`. Called from ~37 sites, e.g. `0x2431a09`
  for `LocalPlayer` and `0x275732c` for `GetService`.
  Its error edges are at `+0x23c01b5` (`je` → skip 64-bit compare) and
  `+0x23c021c` (`jne` → error).

* `0x23c6206` — Luau VM value gate, reads `0x38(%r14)` where `r14` comes from
  the 4th argument. Raises for `read` on values.

`game.Players` (property) and `Game.Players:GetChildren()` succeed after the
`0x243019a` edges are patched; `:GetPlayers()`, `.LocalPlayer` and
`CurrentCamera` still fail, i.e. at least one more gate is live.

## Thread / VM fields

`lua_State` (size 0x88):

| field | offset |
|-------|--------|
| tag / status | 0x00 |
| context pointer (heap) | 0x18 |
| caps-like 64-bit, copied by `luaE_newthread` | 0x38 |
| gt | 0x50 |
| ci | 0x58 |
| stack_last | 0x60 |
| global | 0x68 |
| stack | 0x70 |
| base | 0x78 |
| top | 0x80 |

Writing `0x38` (before and after `luau_load`) does **not** lift the gate, so
the mask read by the gate is not that field.

## Text sealing

Guest text pages are writable only during early load. `patch_load_guard`
(16 MB bytecode limit) works because it runs while the image is still
writable. After the client finishes loading, `mprotect` on the same segment
returns `EPERM`, so on-demand patching of gate code does not work — the gate
must be patched at load time or through a writable structure.

`scratch/gate_mode` still toggles the `0x243019a` edges, but only the value
set at boot is effective (`set_gate(1)` is applied right after the profile
load).

## What still works

* Preload hook, profile by build id, AOB resolver.
* `lua_newthread` + `luau_load` + `lua_resume` on the client thread.
* Writable env shim (`exec/shim.lua`): the client blocks `getfenv`/`setfenv`
  and `_G` is Roblox's shared table, so the shim copies every global it needs
  by name. `getgenv`, `getrenv`, `gethui` are provided.
* `task.spawn` / `task.wait` work; the scheduler resumes coroutines.
* 653 KB IY bytecode loads and executes to line 100.

## Next steps

1. Find the mask the gate actually reads (per-Proto capabilities, or the
   script context behind `lua_State+0x18`), and set it at load time.
2. Or inject through a path that inherits the client's own script
   capabilities: compile with the client's own compiler (`loadstring` is
   sandboxed and throws) or reuse an existing CoreScript closure.
3. `game:GetService(name)` also needs a shim: it returns `nil` for services the
   gate denies, while `game[name]` resolves them.

---

## Appendix — the machinery, read out of `00ce2627` (2026-11-28)

Offsets are `libroblox.so`-relative and match `exec/profiles/00ce2627….ini`.
`file offset == vaddr` in LOAD0, so `/tmp/opencode/guest.so` needs no rebasing.

### The single raise helper — `0x2255fee`

```
0x2255fee(ctx, required_mask, cap_name, flag)
    caps   = [ctx+0x28]                 ; cached mask
    getter = [ctx+0x30]
    if (getter) {                       ; one-shot lazy initialiser
        caps = getter(caps, [ctx+0x18]);
        [ctx+0x28] = caps; [ctx+0x30] = 0;
    }
    if ((required_mask & ~caps) == 0) return;      ; ALLOW
    <format and tail-jump to 0x33a3fa4>            ; raise
```

So the deny edge is the `jne` at `0x2256031`; NOPing it (`90 90`) always takes
the epilogue at `0x2256033` — that is the patch the hook already ships.

### The lazy getter — `0x4500bfd`

```
0x4500bfd(cache, state)
    if (!state) return cache;
    m = [[state+0x48]+0x48]
    p = f(state)                        ; 0x22d2e44, may return 0
    if (p) m &= [p]
    return (cache | ~0xff) & m          ; low 8 bits from the cache, rest from m
```

Measured live on a `lua_newthread` child: `[[child+0x48]+0x48] = 0x303fffffffffff0b`,
which already contains bit 34 (`Players`). That is why granting it (`~0`) is not
the thing that unblocks `LocalPlayer` — `0x2255fee` was never the failing edge
for that property.

### The per-Instance gate — `0x243019a`

37 call sites, e.g. `0x242f9db`, `0x243048e`, `0x2433e15`, `0x2440191`.
Callers only invoke it when

```
[ [L+0x18] + 0x190 ] != 0     ; byte test at the caller
[ L + 0x93 ] != 0             ; byte test at the caller
```

Both were observed `0x00` on a fresh child thread except `+0x190`, which holds a
pointer whose low byte is non-zero. Zeroing that byte and `L+0x93` made
**no difference** — the property read still raised, so this path is not the one
that reports `Players` either.

### The value gate — `0x23c6206`

```
r12 = arg3 (held mask)     r14 = [arg4]
allow  <=>  ([r14+0x38] & ~arg3) == 0
```

Three call sites only (`0x23c5dcc`, `0x23c5e61`, `0x2502d86`); `arg3` is
threaded down from the caller and is not reachable as a single writable field.

### The TLS accessor — `0x2c09be0(key, 1)`

Returns the calling thread's security context (lazily constructed from the
descriptor at `key`). Keys seen at capability sites:

| key | sites | used by |
|---|---|---|
| `0x713E8A8` | 338 | property accessors (`0x242f995` → `0x242f9a1`) |
| `0x7203480` | 23 | the VM gates themselves (`0x23c6276`, `0x24316xx`) |
| `0x712E660` | 1318 | most common TLS slot in the image |

The context is **per thread**, so writing it is safe, but each call site
re-arms `[ctx+0x30]` with the getter immediately before the check, which
recomputes `[ctx+0x28]` from the data above. No single data write survives that.

### Verdict on the data-side grant

Tried and measured, none sufficient on their own:

1. `[ctx+0x28] = ~0`, `[ctx+0x30] = 0` — recomputed by the next call site.
2. `[[L+0x48]+0x48] = ~0` (the VM cap set) — written and read back, no effect.
3. `L+0x93 = 0` and `[[L+0x18]+0x190] = 0` — no effect.

What does work, and is now shipped: the resident text patch (`gate_mode = 2`,
five sites, `GATE on raise=9090 vm=e9e9 inst=eb9090`) **plus** the `sendto`
family repair in `HOW_IT_WORKS/Network_death.md`, which removes the reason a
resident patch used to kill the session. With both, `Players.LocalPlayer`,
`Players:GetPlayers()` (14 players) and `Workspace.CurrentCamera` all resolve
and Infinite Yield loads with `status 0`.

The remaining data-only route, if it is ever worth another pass: find where
`arg3` of `0x23c6206` is produced. One call site passes
`rdx = 0xffffffffffffffff`, so the value is a plain mask and there is a field
behind the other two sites.


---

## Build `13370089d386084707905b264a71676e09fdd532` (2026-12-18)

The new Roblox build reorganized `lua_State`, `LuaTable`, `Proto` and split
the capability layer. Profile generated by `tools/aob/aob_dump.py`; executor
`PROFILE` log confirms:

| item | RVA / offset |
|---|---|
| `luau_load` | `0x245547a` |
| `lua_newthread` / `luaE_newthread` | `0x2452f1c` / `0x2452fd7` |
| `lua_resume` | `0x245b857` |
| `luau_execute` | `0x353e836` |
| `lua_pushlstring` | `0x2364f3d` |
| `stack_init` | `0x3548e44` |
| `dispatch_table` | `0x6f15f60` |
| `lua_State`: global / stack / top / base / gt / ci / base_ci / end_ci / stack_last / size_ci | `0x18 / 0x40 / 0x38 / 0x20 / 0x68 / 0x30 / 0x50 / 0x48 / 0x28 / 0x84` |
| `LuaTable`: lsizenode / readonly / nodes / array / metatable | `0x04 / 0x06 / 0x10 / 0x20 / 0x28` |
| `Proto`: source / constants / sizek / nested protos / sizep | `0x08 / 0x60 / 0xa8 / 0x90 / 0x9c` |

Capability gates were located and are now resolved by AOB signatures into the
profile (`cap_raise`, `cap_gate_inst`, `cap_gate_parallel`, `cap_gate_vm`,
`cap_method_branch1`, `cap_method_branch2`):

* `cap_raise` `0x22f2e9a` — shared checker called by `cap_gate_inst` and VM sites.
* `cap_gate_inst` `0x24c5146` — 40-call per-Instance gate.
* `cap_gate_parallel` `0x245cbc0` — parallel/sandbox gate.
* `cap_gate_vm` `0x24d1326` — VM value gate (reads byte `L+0x95`).
* Instance method dispatcher branches at `0x245ca4e` and `0x245cad0` —
  capability failure branches redirected to their allowed continuations.

The four void gate entries are patched to `ret`; the two method branches are
patched to unconditional jumps to their allowed continuations. All six pages
are dual-mapped before client load. Tested with `scratch/gate_mode = 2`:
`game:GetService("Players")`, `Players.LocalPlayer`, `Players:GetPlayers()`
and `workspace.CurrentCamera` resolve; UNC `67/83` on the home place, with the
same remaining failures listed above plus `getloadedmodules`/`Character.Animate`
artifacts of not being in a game place.
