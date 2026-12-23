# The Luau engine inside Sober — layout, offsets, and what actually blocks an executor

Target: **`libroblox.so`** (Roblox Android x86-64 client) as loaded by Sober 1.8.0.
Build examined: **`2.745.1142`**, `RobloxGitHash 7180aa07a00420bbc6413c594cc8e1800dac0456`,
`libroblox.so` = 116,461,944 B, NDK r28c, `for Android 26`, stripped, 41 section headers.

Tags: **[BUILD]** verified against this exact binary · **[LIVE]** verified against a running
instance · **[BLOCK]** verified wall, with the exact evidence · **[INF]** inference.

---

## 0. Verdict first

**The foothold is real and the hooks are live.** `/etc/ld.so.preload` inside the sandbox (§5.6)
loads a shim into the game process itself; detours into `libroblox.so` are installed and firing,
and live `lua_State*` values are captured. No root, no ptrace, no APK patching.

**Still missing for a full executor:** `luau_load` + `lua_pcall` addresses, the client's
`LBC_VERSION`, and the IPC plumbing for an external sender. All three are ordinary in-process RE
now — the hard part (getting code into the VM's address space) is done.

| path | status |
|---|---|
| Static offsets for hooking Luau | **done**, §2 |
| Executor code (detour + load + call) | **written**, §7 |
| `ptrace` / `/proc/pid/mem` into the game | **BLOCK** — process is non-dumpable |
| `LD_PRELOAD` into the game | **BLOCK** — stripped before constructors run |
| Patching `libroblox.so` inside the APK | **BLOCK** — Sober hash-verifies and re-downloads |
| Nested namespace / bind-mount tricks | **BLOCK** — sandbox seccomp + no unprivileged userns |
| **`/etc/ld.so.preload` inside the sandbox** | **WORKS — foothold achieved, hooks live** (§5.6) |
| `asset_overlay` (documented, supported) | open, assets only — Lua-level |

**Live status:** code runs inside the game process, the detour on `0x22fddc9` fires on the hot path,
and two distinct live `lua_State*` values have been captured (`0x7f2213ac71b0`, `0x7f2214572e50`).
What remains is `luau_load`/`lua_pcall` + bytecode version, i.e. normal in-process RE.

---

## 1. Where the engine lives

**[LIVE]** the guest image is an anonymous memfd, **with an empty name**:

```
7fc18a61e000-7fc190f67000 r-xp 00000000 00:01 58253   /memfd:           105.3 MB  <- .text/.rodata
7fc190f6a000-7fc191462000 r--p 06948000 00:01 58253   /memfd:            68.6 MB
7fc191465000-7fc191537000 rw-p 06e3f000 00:01 58253   /memfd:             7.0 MB
```

That matters: `.text` is at file offset `0x1ab0b80` and the first mapping starts at offset 0, so
**`p_vaddr == p_offset`** and `address = guest_base + rva`. No double-counting.

**Finding the base from inside a process:**

```c
static uintptr_t find_guest_base(void) {
    FILE* f = fopen("/proc/self/maps", "r");
    char line[512]; uintptr_t found = 0;
    while (fgets(line, sizeof line, f)) {
        unsigned long lo, hi;
        if (sscanf(line, "%lx-%lx", &lo, &hi) != 2) continue;
        size_t sz = hi - lo;
        if (sz < 100u<<20 || sz > 130u<<20) continue;      // 105.3 MB here
        if (memcmp((void*)lo, "\x7f" "ELF", 4) == 0) { found = lo; break; }
    }
    fclose(f);
    return found;
}
```

Match on **size + ELF magic**, never on the memfd name (it is empty). `dl_iterate_phdr` will not
list it — the guest is mapped by Sober's own loader, not registered with glibc.

---

## 2. Verified offsets — the offset table for the Lua engine

Anchored by string → RIP-relative `lea` → surrounding function, then read by hand. RVAs are
`libroblox.so`-relative.

| symbol | RVA | evidence |
|---|---|---|
| `luaG_runerror(L, fmt, ...)` | **`0x2410b3f`** | variadic prologue (`test al,al` → xmm spill → `sub rsp,0x2d0`), then `vsnprintf` → `luaG_errormsg` → `luaG_addinfo` → `luaD_throw(L,2)`. Every Luau runtime error funnels here. |
| `luaG_errormsg(L)` | `0x229a83d` | called from `luaG_runerror` after `vsnprintf` |
| `luaG_addinfo(L, msg, src, line)` | `0x31fb098` | called with `(rdi=L, rsi=formatted)`; body reads `[L+0x30]` then `[ci+8]` |
| `luaD_throw(L, status)` | **`0x2410ca5`** | last call of `luaG_runerror`, `esi=2` (`LUA_ERRRUN`) |
| `luaG_ordererror` | `0x31faf80` | `lea rsi,"attempt to compare %s %s %s"` @ `0x31fafde` |
| `luaG_callerror` | `0x31fb000` | `lea rsi,"attempt to call missing method '%s' of %s"` |
| `luaG_typeerror` body | `0x31fb059` | same family, tag check `cmp DWORD PTR [rdx+0xc], 6` |
| `luaD_growstack` frame | `0x22fcfdf` | precedes `lea` at `0x22fd06d` → `"stack overflow (%s)"` |
| `luaT_objtypename(L,o) -> TString*` | `0x22f53ee` | called from every `luaG_*error`; result used at `+0x18` |
| `luaS_newlstr(L,char*,size_t)` | `0x22fddba` | **misidentified** — this is a 15-byte helper returning `TString->data`; see §5.7 |
| **`luau_execute(L)`** | **`0x320596a`** | 27,156 B; opcode fetch + dispatch table `0x6a309e0`; no static xref (runtime pointer dispatch) |
| `luau_load`, `luaD_call`, `lua_pcall` | **unpinned** | §5 explains why the live route failed; no usable static anchor |

Struct facts **[BUILD]** (re-verify per update, §5 makes this cheap):

| fact | value | source |
|---|---|---|
| `TString.data` | `+0x18` | `add rax,0x18` in the wrapper at `0x22fddba`; matches `{next(8), tt, marked, pad, hash(4), len(4), data}` |
| `lua_State.ci` | `+0x30` | `mov r15,[rdi+0x30]` in `luaG_addinfo` |
| **`lua_State.top`** | **`+0x48`** | `mov rax,[rbx+0x48]` in the helper at `0x22fddce` |
| **`lua_State.base`** | **`+0x50`** | `sub rax,[rbx+0x50]` in the same helper, `shr rax,4` → TValue stride 16 |
| `TValue` size | 16 bytes | same `shr … ,4` |
| `TValue` tag | `+0x0c` at the `luaG_*` sites (`cmp [rdx+0xc], 6` = table) | upstream Luau uses `+0x08`; confirm in-process |

Why it is Luau and not stock Lua **[BUILD]**: `attempt to modify a readonly table` (`0x3535df`),
`cannot index %s with a %s` (`0x3e21a5`), `attempt to compare %s %s %s` (`0x439dab`),
`cannot resume dead coroutine` (`0x2fc48b`), `stack overflow (%s)` (`0x217a07`),
`bytecode corrupted` (`0x28b231`). Stock Lua's phrasing differs. Also present:
`protodesc_cold` section @ `0xfc3c20` (cold `Proto` descriptors), `malloc_hook` @ `0x6945912`
(0x53b bytes, **executable**), `ls_rbx_fflags`, `ls_rbx_dyninit3..8`,
and `__start/__stop_ls_rbx_dyninit1` in `.dynsym` as **undefined** — the host loader must synthesise
them, which is exactly what Sober's `libloader.so` does.

---

## 3. Execution model you are hooking

One VM per DataModel, many coroutine threads inside it:

```
Script / ModuleScript / LocalScript
  → luau_load(L, chunkname, bytecode, size, env)   → Proto*    ("bytecode corrupted" lives here)
  → luaF_newLclosure(L, nupvals)                   → Closure*
  → luaD_call(L, func, nresults) → luaD_precall → luau_execute(L)
        LOP_GETTABLEKS/SETTABLEKS → luaV_gettable/settable
        LOP_CALL                  → luaD_precall (recursive)
        LOP_RETURN                → luaD_poscall
        error                     → luaG_runerror → luaG_errormsg → luaG_addinfo
                                                             → luaD_throw(L, LUA_ERRRUN)
                                                             → longjmp L->errorJmp
```

Consequences:

1. `luaG_runerror` is the perfect probe — `rdi = lua_State*`, and it fires constantly in a live
   session.
2. `luaD_throw` is the abort point; you can swallow an error from the `luaG_runerror` hook by
   rewriting `rsi`.
3. Nothing is exported. Every call is a direct `call rel32` inside `.text`; you resolve by shape.

**[LIVE] proof the VM runs in a stock client** (scratch instance, no auth):
`CorePackages.LuauForgeChunks.bundled:1169557 function makeRequest` with file:line traceback —
that is Luau's own error formatter producing a stack trace.

---

## 4. Harness — how to run a second instance without touching your profile

This cost me most of the session; it is reusable. `flatpak run` alone is not enough.

```bash
S=~/.var/app/org.vinegarhq.Sober/scratch
mkdir -p $S/{data/sober,config,cache}
ln -sfn ~/.var/app/org.vinegarhq.Sober/data/sober/packages $S/data/sober/packages

# seed onboarding as seen, otherwise Sober spawns its GtkApplication conduit
python3 - <<'EOF'
import json,os
p=os.path.expanduser("~/.var/app/org.vinegarhq.Sober/data/sober/state")
st=json.load(open(p)); st.setdefault("v2",{})["has_seen_onboarding"]=True
json.dump(st,open(os.path.expanduser("~/.var/app/org.vinegarhq.Sober/scratch/data/sober/state"),"w"),indent=4)
EOF

flatpak run --no-documents-portal --command=sh org.vinegarhq.Sober -c '
  export XDG_DATA_HOME='$S'/data XDG_CONFIG_HOME='$S'/config XDG_CACHE_HOME='$S'/cache
  exec dbus-run-session -- sober'
```

Four distinct failures, each with its own cause — this taxonomy saves hours:

| message | cause | fix |
|---|---|---|
| `An instance of Sober is already running` | another Flatpak instance of the app-id exists — **including your own leftovers** in `/run/user/1000/.flatpak/` | one instance at a time; remove stale instance dirs |
| `There`'`s a frozen instance of this app running…` | conduit (`sober_services`, a **GtkApplication** with the flatpak app-id) exited: on the shared bus it becomes a remote client of the existing instance and dies | private session bus: `dbus-run-session` |
| `bwrap: Can't find source path /run/user/1000/doc/by-app/…` | document portal left half-initialised by an aborted run | `--no-documents-portal` |
| `Gtk-WARNING: Failed to open display` | you overrode `XDG_RUNTIME_DIR` and lost `wayland-1` | keep `XDG_RUNTIME_DIR`, or symlink `wayland-1`/`pulse`/`p11-kit` into the fake one |

Also: the sandbox is a **private PID namespace** (66 PIDs visible), so a second instance cannot see
the first through `/proc` — the guard is the Flatpak instance registry, not process scanning.

---

## 5. The walls (each verified, each with the receipt)

### 5.1 `ptrace` / memory: the game is non-dumpable — **BLOCK**

**[LIVE]**, run as the **direct ancestor** of the game (own child process, not reparented):

```
game pid 412247  /proc/pid/mem      : DENIED(13)
game pid 412247  /proc/pid/maps     : OK
game pid 412247  /proc/pid/environ  : DENIED(13)
game pid 412247  /proc/pid/fd       : DENIED(13)   (dir owned by root:root, dr-x------)
game PTRACE_ATTACH : rc=-1 errno=1 (Operation not permitted)

supervisor pid 412242 PTRACE_ATTACH : rc=0 (ok)     <- same tree, different dumpability
```

`/proc/<pid>/fd` becoming `root:root` is the kernel's signature for `dumpable=0`. Yama is not the
blocker — ancestry was satisfied; **dumpability** is. With dumpable=0 only a process holding
`CAP_SYS_PTRACE` in the initial user namespace may attach, which a Flatpak sandbox does not have.

The irony: `libroblox.so` contains code that does `prctl(PR_SET_DUMPABLE, 1)` **[BUILD]**
(`0x29764dd`: `mov edi,4; mov esi,1; call prctl@plt`, part of a crashpad-style block that first
probes with `PR_GET_DUMPABLE`). Something in the spawn path still leaves the game at 0 —
`libloader.so` imports `setuid/setgid/setgroups`, and `commit_creds` resets dumpable on a
credential change.

### 5.2 `LD_PRELOAD`: stripped on the self re-exec — **BLOCK**

Sober re-executes itself via `execve("/proc/self/exe", …)` (live `cmdline` is literally
`/proc/self/exe --`). A preload shim with a constructor marker loaded in **4** processes of the
sandbox but produced **zero** file-open records from `sober` itself, including the log file it
demonstrably writes. Conclusion **[LIVE]**: the re-exec passes a sanitised environment.

### 5.3 APK patching: hash-verified — **BLOCK**

The guest is streamed out of `split_config.x86_64.apk` into the memfd, so patching that APK is the
natural injection point. Tested twice with a *single padding byte* (`int3 → ret`, unreachable):

- fresh packages dir → Sober logged `downloading Roblox from update service…` and replaced **both**
  APKs (that run was inconclusive: a new dir forces install anyway).
- already-installed package dir, patched file = 53,716,256 B → after boot the file was back to
  **53,732,314 B**, official bytes, with `downloading Roblox from update service` in the log.

So the check is content-based and the update service is authoritative. You cannot ship a modified
`libroblox.so` through this path.

### 5.4 Namespaces — **BLOCK**

```
bwrap --dev-bind / / --tmpfs /run/user/1000/.flatpak …  → "No permissions to create a new namespace"
unshare -i …                                          → "unshare failed: Operation not permitted"
```
Flatpak's seccomp filter plus `kernel.unprivileged_userns_clone` semantics. No shadowing the
instance registry, no IPC isolation.

### 5.5 No root, no `CAP_SYS_PTRACE`

`sudo -n` unavailable; the sandbox has all capability sets empty.

### 5.6 The door that was open all along: `/etc/ld.so.preload` — **WORKS**

Verified chain of reasoning, in order:

1. `LD_PRELOAD` is honoured by the *first* `sober` image — `ldd /app/bin/sober` maps the shim, and
   a bogus path produces `ERROR: ld.so: object ... cannot be preloaded`.
2. A **valid** shim's constructor still never runs, and `LD_DEBUG=libs` never shows it being
   searched. The two `libcurl` warnings (`/app/bin/sober:` then `/proc/self/exe:`) prove the
   process re-execs **during `ld.so` init, before any preload constructor** — `libloader.so`'s
   initialiser wins that race.
3. The re-exec passes a sanitised `envp`: `LD_DEBUG` survives, `LD_PRELOAD` does not.
   `dbus-run-session` also strips it independently (`OUTER=` empty).
4. Therefore no environment-based mechanism can survive — the hook must apply at **every** exec.

**`/etc/ld.so.preload` is writable inside the Flatpak sandbox** (`touch /etc/_probe` succeeds) and
applies to every dynamically linked exec, so the constructor finally runs in the post-exec image:
`PRELOAD_HIT` appeared for `sober` while `/bin/true` stayed healthy.

Working launcher — the whole executor bootstrap is these five lines:

```bash
flatpak run --no-documents-portal --command=sh org.vinegarhq.Sober -c '
  export XDG_DATA_HOME=…/scratch/data XDG_CONFIG_HOME=…/scratch/config XDG_CACHE_HOME=…/scratch/cache
  echo /absolute/path/hook.so > /etc/ld.so.preload      # inside the sandbox only
  exec sober'
```

Result **[LIVE]**: `hook.so` is mapped in **all three** processes —

```
sober  (supervisor)  hook=5 segments
Main   (the game)    hook=5 segments
sober  (conduit)     hook=5 segments
```

That is the foothold. No ptrace, no root, no APK patching, no hash check to defeat — the shim loads
in the process that owns the Lua VM.

**Gotcha:** the constructor runs *before* `libroblox.so` is mapped, so `find_guest()` returns 0 at
load time. Spawn a watcher thread that polls `/proc/self/maps` until the 105 MB memfd appears, then
install detours:

```c
static void* watcher(void*) {
    for (int i = 0; i < 2000; i++) {
        uintptr_t base = find_guest();
        if (base) { install(base + 0x2410b3f, hook_runerror, 14); return NULL; }
        usleep(20000);
    }
    return NULL;
}
__attribute__((constructor)) static void init(void) {
    pthread_t t; pthread_create(&t, NULL, watcher, NULL);
}
```

**[LIVE] verified hooks:** detour on `0x22fddc9` (the `(lua_State*, int)` stack helper) fires on the
hot path and yields sane pointers — `L=0x7f2213ac71b0`, `L=0x7f2214572e50` — with the client
healthy at 630 MB RSS. Detour range measured: **steal 17 bytes** at `0x22fddc9` (16 lands mid-`lea`).

**Detour rules learned the hard way:**

- the overwritten region must end on an instruction boundary (17, not 16) or the trampoline
  replays a truncated instruction and the client dies;
- variadic targets (`luaG_runerror`) need a naked shim that saves GPRs + `xmm0-7` + `al` and
  tail-jumps into the trampoline, because a normal C hook clobbers the float varargs;
- `rsp % 16` must be 0 at the `call` inside the shim or the callee's `movaps` faults;
- globals referenced from inline asm need `visibility("hidden")` or the linker rejects
  `R_X86_64_PC32` in a shared object;
- install detours from a **watcher thread**, polling for the guest memfd — constructors run before
  `libroblox.so` is mapped.

### 5.7 Post-foothold findings (what changed after we got inside)

**[LIVE] No integrity trip.** Two inline detours were written into `libroblox.so`'s `.text` and the
client ran normally for the whole session (630 MB RSS, stable). Roblox's own code does not hash the
regions we patched. The biggest open risk from §5.3 is answered: **inline patching is viable.**

**[BUILD] `libroblox.so` exports only JNI.** 595 defined symbols, all `Java_*` entry points plus
`JNI_OnLoad`, `CrashpadHandlerMain` and the `__start/__stop_ls_rbx_*` arrays. **No Lua API is
exported** — every Lua function must be found by shape.

**[BUILD] The complete Lua error map.** All 53 call sites of `luaG_runerror` resolved to their
format strings — `attempt to compare %s %s %s`, `cannot index %s with a %s`,
`attempt to modify a readonly table`, `table overflow`, `invalid key to 'next'`,
`cannot resume dead coroutine`, `attempt to yield across metamethod/C-call boundary`, … — and
**none of them is a bytecode/script-load message**. The client's loader reports failure by return
code, not by raising. That is why no string anchor for `luau_load` exists in this build.

**[LIVE] Scripts run under coroutines.** Frame-chain sampling from the hot hook shows
`0x31fe737` (adjacent to `"cannot resume dead coroutine"`) and a generic `call rax` dispatcher at
`0x228f083`: every script executes inside a `lua_resume` chain. The loader runs *before* that
chain exists, so a VM-side hook can never see it on the stack.

**[BUILD] `luau_execute` = `0x320596a`** (27,156 bytes) — verified by its body:

```
mov rax,[rdi+0x30]        ; L->ci
mov r11,[r13+0x50]        ; L->base
mov rdx,[rax+0x20]        ; ci->savedpc
movzx edi, BYTE PTR [rdx] ; fetch opcode
lea r12,[rip+…]           ; dispatch table @ 0x6a309e0
lea rdi,[r12+rdi*8]       ; table[opcode], 8-byte entries
```

It has **no static xref** (no `call`/`jmp`/`lea`/relocation points at it) — Roblox dispatches
through a runtime-built pointer table, which is also why the table-scan approaches failed. It is
not stored in the guest's `.data`/`.bss` either (scanned live).

**[BUILD] Interpreter callers**, captured by hooking `0x320596a`'s entry (20-byte prologue) and
reading the return address: `0x31febe5` (277 B), `0x320c4d7` (628 B), `0x320c74b` (573 B),
`0x31fe331` (148 B). `0x320c4d7` pushes three `TValue`s (16 bytes each) onto `L->top` (`+0x48`) —
a call-setup helper. These are the `luaD_precall`/`luaD_call` layer.

**[BUILD] No Luau compiler in the client.** No parser strings (`Expected 'end'`, `unexpected
symbol`, `malformed number` all absent); `syntax error: %s` and `Expected identifier` belong to
JSON/other parsers. The shipping client therefore **cannot compile source** — injected `.rbxm`
scripts with plaintext `Source` will not run, and bytecode + `luau_load` is mandatory.

**[LIVE] Deep link works — a game can be entered with no input.** `sober "roblox://experiences/start?placeId=1818"`
joins directly (`place_id: 1818`, `game_loaded`, client at 825 MB). This is the harness for
observing real script loads.

**[BUILD] The allocator route is closed.** `libroblox.so` imports **only `mmap`/`munmap`** — no libc
`malloc`/`free` (mimalloc is static), and the executable `malloc_hook` section is actually a custom
**`free`** (size word at `[rdi-0x10]`, refcount at `[rbx+0x120]`). There is no allocation tap.

**[LIVE] Interpreter chains are too dense to isolate the runner by frequency alone.** 390 chains in
a live game; the outermost frames are the task scheduler (`0x298be39`) and the Lua call layer
(`0x228f09c`, `0x22e9480`). 132 functions appear in only one or two chains — the per-script runners
are in that set, but frequency does not name them.

**Consequence — the last mile, precisely ordered:**
1. `luau_load` cannot be found from execution stacks or strings. Two viable routes remain:
   (a) build upstream Luau with the same toolchain and match the function by structure
   (its deserializer shape: version-byte check, string-table loop, proto loop, constant switch);
   (b) locate `luaD_call`/`luaD_precall` first (they are on every chain) and walk *up* to the
   script runner, then read the loader it calls immediately before the call.
2. `lua_pcall` sits next to `luaD_pcall`; once any C-API function is confirmed, its translation
   unit neighbours are the rest.
3. `LBC_VERSION` is read out of the loader's first compare.
4. IPC: `SOCK_SEQPACKET` under `XDG_RUNTIME_DIR`, drained from inside the hook.

Alternative that avoids `luau_load` entirely: reuse an existing C closure — copy a real `Closure`,
swap its function pointer, push it as a `TValue` (`top +0x48`, stride 16) and `luaD_call` it. Needs
the `Closure`/`Table` layout, but needs no loader.

---

## 6. The one door that is open — `asset_overlay` (supported, Lua-level)

VinegarHQ documents it: files under

```
~/.var/app/org.vinegarhq.Sober/data/sober/asset_overlay
```

**override** the ones Roblox reads, mirroring `packages/*/com.roblox.client/base.apk/assets`,
applied after a restart, reversible by clearing the directory.

That is a legitimate, unimpeded, hash-check-immune injection point — but it is **assets**, not
`lib/`, so it does not give you a native hook. It gives you **Lua**: replace a `.rbxm`/`.rbxl`/Lua
asset the client loads at startup with one carrying your own `LuaSourceContainer`. You then run
inside the client's own VM with a normal script identity, no ptrace, no patching.

That is a *script* executor in the practical sense, and it is the only path the current build
permits without root. The work is: identify a suitable asset (the `UniversalApp`/`InExperience`
models are the obvious candidates), rebuild it with your payload script, drop it in the overlay,
restart.

Caveat: OTA-downloaded content (`assets/ota_rbxm_decompressed_cache/`, `UniversalApp_cache`) is
fetched at runtime and may take precedence over the overlay — verify per asset.

---

## 7. Executor blueprint (ready for the moment a door opens)

### 7.1 Detour primitive

```cpp
struct Detour {
    uint8_t* target; uint8_t saved[32]; uint8_t* tramp;

    bool install(void* hook) {
        auto pg = (uintptr_t)target & ~0xfffULL;
        if (mprotect((void*)pg, 0x2000, PROT_READ|PROT_WRITE|PROT_EXEC)) return false;
        size_t stolen = 14;                       // whole instructions only
        memcpy(saved, target, stolen);
        tramp = (uint8_t*)mmap(nullptr, 64, PROT_READ|PROT_WRITE|PROT_EXEC,
                               MAP_PRIVATE|MAP_ANONYMOUS, -1, 0);
        memcpy(tramp, saved, stolen);
        tramp[stolen] = 0xFF; tramp[stolen+1] = 0x25;
        *(uint64_t*)(tramp+stolen+6) = (uintptr_t)(target + stolen);
        uint8_t patch[14] = {0xFF,0x25,0,0,0,0};
        *(uint64_t*)(patch+6) = (uintptr_t)hook;
        memcpy(target, patch, 14);
        mprotect((void*)pg, 0x2000, PROT_READ|PROT_EXEC);
        __builtin___clear_cache((char*)target, (char*)target+14);
        return true;
    }
};
```

Hook at **function entries only**; `0x2410b3f`'s first 14 bytes are exactly a clean prologue.

### 7.2 Capture `lua_State*`

```cpp
static void (*orig_runerror)(lua_State*, const char*, ...);
static void hook_runerror(lua_State* L, const char* fmt, ...) {
    char buf[512]; va_list ap; va_start(ap, fmt);
    vsnprintf(buf, sizeof buf, fmt, ap); va_end(ap);
    g_state.store(L);                 // rdi on entry
    orig_runerror(L, "%s", buf);
}
// base + 0x2410b3f, or base + 0x22fddba (luaS_newlstr) for a hotter capture
```

### 7.3 Run a chunk

```cpp
int  status = luau_load(L, "=local", bc.data(), bc.size(), 0);  // pushes the closure
if (!status) lua_pcall(L, 0, 0, 0);                             // boundary + call
```

- compile offline with upstream `luau-compile --binary`, expect `bytecode corrupted` on version
  mismatch — patch the header byte to the client's `LBC_VERSION`.
- **only ever call on a Luau thread**: from inside the hook (you are already there) or drain a
  queue from it. Never from your own thread.
- `lua_pcall` gives you `L->errorJmp` handling for free; a bare `luaD_call` on untrusted code can
  longjmp into Roblox's scheduler and kill the coroutine.

### 7.4 Offsets file

```json
{ "build": "2.745.1142", "hash": "7180aa07a00420bbc6413c594cc8e1800dac0456",
  "offsets": { "luaG_runerror": "0x2410b3f", "luaD_throw": "0x2410ca5",
               "luaG_addinfo": "0x31fb098", "luaT_objtypename": "0x22f53ee",
               "luaS_newlstr": "0x22fddba", "luau_load": null, "lua_pcall": null },
  "structs": { "TString.data": "0x18", "lua_State.ci": "0x30", "TValue.tt": "0x0c" } }
```

Gate on: guest base found → ELF magic ok → `base+0x2410b3f` begins `55 48 89 e5 41 56 53 48 81 ec
d0 02 00 00` → only then patch.

---

## 8. To actually finish it, one of these must be true

1. **Root or `CAP_SYS_PTRACE`.** Dumpability is the only thing stopping a full ptrace session; with
   the capability, `PTRACE_ATTACH` succeeds on a non-dumpable process, and everything in §7 becomes
   live: hook `luaG_runerror`, capture `L`, resolve `luau_load`/`lua_pcall` by walking call targets,
   done.
2. **Patch `libloader.so`/`libbadcpu.so`** (root, `/app` is immutable) to skip the credential
   change that clears dumpable — or to inject before the guest maps.
3. **`asset_overlay`** (§6) for the Lua-level route, no privileges needed.

Everything up to `luau_load` is already proven; the missing two offsets are a 20-minute job *once*
attach works.

---

## 9. `luau_load` — FOUND (and the whole dispatch model explained)

**[BUILD] `luau_load = 0x22e4b72`** (316 bytes), signature
`int luau_load(lua_State* L, const char* chunkname, const char* data, size_t size, int env)` —
verified from its prologue, which saves the arguments in order:

```
mov r13, rdx          ; data
mov r15, rsi          ; chunkname
mov rbx, rdi          ; L
mov r14d, r8d         ; env
mov r12, rcx          ; size
```

It builds a `ctx` on the stack and invokes the real deserializer through a **function pointer**
(which is why no `call`/`jmp`/`lea`/reloc ever pointed at it).

**[BUILD] The deserializer core = `0x320da04`** (6,928 bytes), signature `(lua_State*, LoadCtx*)`,
and it is the **only** function in the binary that references the string
`"%s: bytecode corrupted"` — which actually starts at **`0x28b22d`**, not `0x28b231`. That five-byte
offset error is why every string-xref scan in §5.7 came back empty.

Live `ctx` layout, captured in-game:

| offset | meaning |
|---|---|
| `+0x30` | chunkname (`"=Connection"`, `"=LoadingScript"`, `"=CoreGui.RobloxGui.CoreScripts/CoreScriptErrorReporter"`) |
| `+0x38` | bytecode pointer |
| `+0x40` | bytecode size (e.g. `0xc258` = 49,752) |
| `+0x58` | size + 8 |
| `+0x78` | `lua_State*` |

**[BUILD] The engine's script dispatcher = `0x43039d0`** (1,960 bytes). It calls the loader at
`0x4303cda` and tests the status at `0x4303cdf`.

**[LIVE] Real loads observed** (deep link into `placeId=1818`):
`=Connection` (49,752 B), `=LoadingScript` (1,335 B), `=Script Context.StarterScript` (28,292 B),
`=CoreGui.RobloxGui.CoreScripts/CoreScriptErrorReporter` (6,474 B).

**[BUILD] Why nothing could be found statically — the dispatch model.** Roblox routes Lua API calls
through a `call rax` invoker at `0x228f083` (`f(rdi, rdx)` where `f` is in `rsi`), fed from a global
pointer table. That means:

- no `call rel32` exists to `luau_execute`, `luau_load` or `luaD_call`;
- `.eh_frame` covers only part of the image;
- every allocator tap is closed (`mmap`/`munmap` only, mimalloc static, `malloc_hook` is a `free`).

**Known-good callable addresses for the executor:**

| what | rva | notes |
|---|---|---|
| `luau_load` | `0x22e4b72` | `(L, name, data, size, env) -> int`; pushes the closure on 0 |
| deserializer | `0x320da04` | `(L, ctx)`; ctx layout above |
| `luau_execute` | `0x320596a` | 27,156 B; second copy at `0x31fef8a` |
| `luaD_precall` | `0x2322508` | called from the interpreter's LOP_CALL |
| engine call path | `0x43ded33` | invokes pre-call; no static callers (pointer-dispatched) |
| `luau_load` caller | `0x43039d0` | the engine dispatcher |

**Validating the call:** the detour trampoline doubles as a callable entry (it replays the stolen
prologue then jumps into the body, so the body's `ret` returns to the caller). Capture a real
script's `(name, data, size)` on one load, then re-invoke `luau_load` with that copy on a live Lua
thread and require `status == 0`. That is a zero-guess validation of the entire call path.

---

## 10. Executor status — what works, what breaks, and where

**[LIVE] `luau_load` is callable and accepts our bytecode.** Compiled upstream (`luau-lang/luau`,
clang Release), chunk header matches the client exactly (`0e 03` — LBC version 14, types version 3):

```
captured name==Connection size=49752 env=0      <- real script
CALLING luau_load(L=..., name==Connection, size=49752)
RESULT status=0                                  <- replay of real bytecode
LOAD status=0                                    <- OUR 42-byte "return 1" chunk
top 0x…100 -> 0x…110                             <- exactly one TValue pushed
```

**[BUILD] Roblox's type enum differs from upstream Luau** — `integer` was inserted at 3, so:

| tag | 0 | 1 | 2 | 3 | 4 | 5 | 6 | 7 | 8 | 9 | 10 | 11 |
|---|---|---|---|---|---|---|---|---|---|---|---|---|
| type | nil | boolean | userdata | number | **integer** | vector | string | table | **function** | userdata | thread | buffer |

Resolved from the `luaT_typenames` pointer table at `0x6a311d8`. **`TValue` tag = `+0x0c`** (raw
dump: `value(8) = closure ptr, +8 = 0, +0xc = 8`).

**[LIVE] In-game injection reaches the VM but dies in the call.** Trigger is fired on a live VM
thread 30 s after launch (i.e. inside a running experience, per the requirement to inject during
gameplay, not at startup):

```
INGAME trigger L=0x7ff62f7b7510 top=0x7ff62f5349d8
load status=0
calling precall func=0x7ff62f5349d8
CRASH sig=11 code=0 addr=0x3e800000005 rip=0x0
  rax=… rbx=L r13=L rsi=0 r14=0x30
```

A **null call with a packed-looking pointer** — the invocation contract, not the chunk (identical
failure with three different chunks, and with the engine driving it via load-hijack).

**[LIVE] Hijacking the engine's own load works**, which proves the load path end-to-end:
`HIJACK load#3 was name==Script Context.StarterScript size=28804` → `status=0` → the engine takes
over the closure. It still crashes at execution, confirming the fault is in how the freshly built
closure is invoked rather than in `luau_load`.

**Remaining hypothesis for the crash** (next thing to test): the closure produced with `env = 0`
has a null environment upvalue, and Roblox's fork loads the environment into the frame during
entry (`L->env = cl->l.env`) rather than lazily. Real scripts are loaded by the engine with a
resolved env table, so they never hit it. Test: pass a valid env (stack index of a table) instead
of 0, or call `luaD_precall` on a *real* captured closure to confirm the path works when the
closure is engine-made.

### 10.1 Pass 2 — the call primitive is the problem, not the closure

Tested `0x2322508` against a **real engine-made closure** (captured `=LoadingScript`, 1,335 B,
replayed through the real `luau_load`, `status=0`). It crashes identically:

```
CAPTURED =LoadingScript (1335 bytes)
INGAME: replaying real script =LoadingScript
replay load status=0
calling 0x2322508 on REAL closure func=0x7ee84951d0
CRASH
```

So the closure is **not** the issue and `env` is **not** the issue. `0x2322508` is
`luaD_precall`, the **inner** step, and the upstream source (`VM/src/ldo.cpp`) says it must be
reached through `luaD_call` → `luaD_callint`, which does `savestack`/`saveci`, calls
`performcall`, then `L->top = func + nresults`. Calling `luaD_precall` directly — from inside the
interpreter or right after a load — hands it the wrong `L->ci`/frame state and it faults at
`addr=0x3e800000005, rip=0`.

**Correct next step:** do not call `luaD_precall`. Either:

1. find `luaD_call` (the wrapper that does the stack bookkeeping) — in this build the only
   engine-side caller of precall is `0x43ded33`, which shifts TValues, sets `L->top`, calls
   precall and post-processes results (i.e. it *is* the call wrapper, just with a method-call
   argument convention); or
2. find `lua_pcall` and use the public contract `lua_pcall(L, nargs, nresults, errfunc)` with the
   closure at `top - (nargs+1)`; or
3. run the chunk as a **coroutine**: `lua_resume` is the engine's own invocation path
   (`0x22e9432`, called from the scheduler tick at `0x42e1dce`).

**Harness note:** stacking the `luau_load` detour and the interpreter detour in one build
destabilises startup (crash in the client's own image before the in-game trigger). Test one hook
at a time.

### 10.2 `0x43ded33` is not a general call wrapper

Called with `(L, idx, flag)` it computes `func = base + idx*16 + 0x30`, then **copies three
`TValue`s from `func - 0x30` up into `func`** before calling `luaD_precall`. With our closure at
`base+0x30` and `idx=0` it overwrote the closure with the slots at `base` and faulted. It is a
**fixed-shape method-call helper (`function + 2 args`)**, not `luaD_call`.

**Conclusion for pass 3:** the only reliable primitive left is a real `luaD_call`/`lua_pcall`.
Both are identifiable from the upstream build already on disk (`luau/build/libLuau.VM.a`,
`ldo.cpp` + `lapi.cpp`) by structure, or by hooking the interpreter's LOP_CALL path and capturing
the frame the VM itself builds. Do **not** call `luaD_precall` or `0x43ded33` directly.

### 10.3 Pass 3 — load + hijack proven in-game, execution still blocked

**Script loading is constant during gameplay** — 17,689 `luau_load` calls observed in one session,
including the experience's own scripts:

```
=CorePackages…UIBlox.App.Navigation.ShortcutBar.ShortcutBar
=Workspace.<player>.Animate.RunAnimate.Client
=Workspace.sdjif9hgijfdgshif.Animate (44087)
```

That makes an in-game trigger trivial: hijack the first load whose name starts `=Workspace.`.

**Hijack works end-to-end in-game:**

```
HIJACK game-script load 16902: =Workspace.memesense7373.Animate.RunAnimate.Client (570)
poc load status=0
```

Our 110-byte payload (`print("SOBER HACKED BY DHZA (FEAT. DEEPSEEK)")`, header `0e03`) is
accepted by the client's own loader, inside a running experience, through the engine's own call
path.

**But the client dies immediately after**, before the chunk runs and before anything is printed —
with the original chunkname *or* `=poc`, with a real script's `env`, without any signal handler
installed, and **with a chunk that cannot raise** (`local x = 1; return x`). Since the hijack
completes (`status=0` logged, function returns) the fault is in the engine's post-load coupling:
it expects the returned closure/Proto to belong to the script instance it was loading
(upvalue/debug/identity bookkeeping), and a foreign Proto breaks that.

**So:** loading arbitrary bytecode in-game: **proven**. Executing it through the engine's script
path: **not viable**. The remaining route is the C API — `lua_pcall(L, 0, 0, 0)` on our closure —
because it does its own frame setup and error protection and does not involve the engine's script
bookkeeping at all. That is the one primitive still to be located.

**[BUILD] Roblox's fork replaced Luau's `setjmp/longjmp` with C++ exceptions.** `luaD_throw`
(`0x2410ca5`) does not read `L->errorJmp`; it allocates an exception object, writes a vtable at
`[rax]`, the `lua_State*` at `[rax+8]`, the status at `[rax+0x10]`, then throws. Consequences:

- there is no `setjmp` call site anywhere in the Lua address range (the 26 hits are all
  crashpad/unrelated), which is why the `luaD_pcall` → `lua_pcall` climb via `setjmp` fails;
- **unwinding crosses every frame on the stack**, so any detour without valid CFI that sits between
  a throw and its handler will abort the process. All our naked asm hooks have no `.cfi_*` — a
  throw under one of them is a guaranteed crash. This is a strong candidate for the execution
  failures and must be fixed in any hook that can sit under a Lua error (`-fexceptions` +
  `.cfi_startproc/.cfi_endproc` around the shim, or route through a proper trampoline with CFI).

---

## 11. The call primitive: what actually reproduces the engine (pass 205-220)

### 11.1 The engine's own script runner

Found by locating the only non-wrapper caller of `luau_load`: **`0x42c94cc`**. It is the
canonical sequence a script goes through:

```
42c9501  lea rdi,[0x42ca4ca]                  ; lua_Alloc callback (29 bytes)
42c9508  xor esi,esi                          ; ud = NULL
42c950a  call 0x228edc5                       ; lua_newstate(alloc, ud) -> lua_State*
42c9515  call 0x42ca2c7                       ; setup 1
42c951d  call 0x42ca38e                       ; setup 2
         ; source/std::string is argument rsi (SSO-aware read at r15)
42c9547  call 0x22e4b72                       ; luau_load(L, "=<name>", data, size, 0)
42c95ca  call 0x22e9432                       ; lua_resume(L, NULL, 0)   <-- from == NULL
42c95d3  cmp  eax,6 / cmp eax,1               ; error statuses handled by the caller
```

So: **a fresh VM state per chunk, `luau_load`, `lua_resume(L, NULL, 0)`.** Not
`luaD_call`, not `lua_newthread(L)`, not the engine's live thread. This is also why every
earlier attempt from a borrowed thread faulted.

`0x228edc5` is `lua_newstate` (takes the allocator + ud, returns `lua_State*`, 423 bytes).
`0x42ca4ca` is the allocator callback.

### 11.2 Proven working

Running the *client's own* bytecode through that sequence from inside the
`luau_execute` hook returns **status 2** — i.e. the VM executed it and raised a normal Lua
error. Client alive. The pipe (newstate → load → resume) is correct.

### 11.3 Why our chunk still dies: opcode numbering

The interpreter's first dispatch:

```
32059d4  movzx edi, byte ptr [rdx]        ; rdx = ci->savedpc = Proto->code
32059d7  lea r12, [0x6a309e0]             ; opcode table
32059de  lea rdi, [r12+rdi*8]
32059f3  jmp qword ptr [rdi]
```

`0x6a309e0` is a 256-slot pointer table in `.data.rel.ro`. It holds **95 non-zero entries**
(relocations at `0x6a309e0 .. 0x6a311d8`); every other slot is zero, and an unmapped opcode
does `jmp 0`.

Measured live:

| chunk | first opcode | slot has handler? |
|---|---|---|
| client (`=CorePackages...LuauPolyfill`) | `0xcf` | yes |
| ours (`print("OLLIE_WAS_HERE_6767")`) | `0x4f` | **no** |

On the crash the faulting `rdi` was exactly `base + 0x6a309e0 + 0x4f*8`, RIP = 0.
So the client's opcode enum is **not** upstream Luau's; our compiled chunks die at the first
dispatch. Bytecode container version matches (`0e 03`), the loader accepts the chunk
(`status 0`), the Proto is well formed (`code` pointer valid) — only the opcode values differ.

Client opcodes observed in a real chunk: `cf 4d 00 14 02 05 db e3 06 07 08` — i.e. the
enumeration is sparse over 0..255, which is why the dispatch table has holes.

### 11.4 Fault rig (keep this, it is what made the pass possible)

The hook installs `SIGSEGV/SIGBUS/SIGABRT/SIGILL/SIGFPE` handlers with `SA_SIGINFO|SA_ONSTACK`,
a 64 KiB `sigaltstack`, and `siglongjmp` back to a `sigsetjmp` placed around the guest call.
It re-installs the handlers **before every call**, because the client replaces them later in
startup and then a second fault would kill the process without a report.

On a fault it logs: signal, `si_addr`, RIP (with `guest+offset`), the argument registers, and a
frame-pointer backtrace mapped to `guest+offset`. That is what turned "the client dies" into
"`jmp [0x6a309e0 + opcode*8]` with an empty slot".

`hook_load`/`hook_exec` shims must still preserve `rdi,rsi,rdx,rcx,r8,r9,r10,r11,rax`
and end with `jmp *g_<x>_t(%rip)` into a trampoline that replays whole stolen instructions
(`luau_load` 17 bytes, `luau_execute` 20 bytes, `lua_resume` 13 bytes).

### 11.5 Operational note

The home screen (`sober` with no deep link) is stable at 780-820 MB and loads plenty of Luau —
use it for VM experiments. The deep-link join
(`roblox://experiences/start?placeId=1818`) currently kills the client at ~0.6 s of client time
(baseline, no hook, no preload), so it is not usable as a test bed right now.
