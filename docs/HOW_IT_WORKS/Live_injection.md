# Live injection into a running Sober client

Everything here was measured on client build 2.745.1142 / RobloxGitHash 7180aa07
(2026-11-27). RVAs match `exec/exec_hook.cpp`.

## What "live injection" means here

`exec/live_inject` + `exec/sup_stage.so` load `exec_hook.so` into the **already
running** game process. No `/etc/ld.so.preload`, no relaunch, no restart, no
loader configuration. Sober is started normally.

```
flatpak run ... --command=sh org.vinegarhq.Sober -c 'exec sober'    # clean start
exec/live_inject --lib .../sup_stage.so --launch <that command>     # after boot
```

`live_inject` waits for the Sober supervisor to appear, attaches to it with
ptrace, and remote-`dlopen`s `sup_stage.so` inside it. The stage then reaches the
guest from inside the supervisor, which is the only process in the tree with a
ptrace relationship to the game.

## The walls, measured (each with a receipt)

**1. The guest is non-dumpable and has zero capabilities.**

```
/proc/<game>/fd            dr-x------ root root     -> dumpable = 0
/proc/<game>/status        CapEff: 0000000000000000
/proc/<game>/status        TracerPid: <supervisor>
```

Consequence (`kernel/ptrace.c: ptrace_access_vm`): the dumpable check rejects
`PTRACE_PEEKDATA/POKEDATA` **even for the tracer**, with `EIO`. Registers
(`GETREGS/SETREGS`), `CONT`, `DETACH` still work. That is why an earlier attempt
to hook the supervisor's tracer loop and write guest memory produced `EIO` on
every peek.

**2. ptrace is per-thread.** A thread other than the one that forked/attached the
guest gets `ESRCH`. Measured with a two-thread probe:

```
main:   GETREGS rc=0      (Success)
thread: GETREGS rc=-1     errno=3 (No such process)
```

The stage therefore installs a `SIGUSR2` handler and signals every thread of the
supervisor; the handler runs in the tracer thread's context, where ptrace against
the guest is legal.

**3. The supervisor's syscalls are raw.** It is built on inline `syscall`
instructions (no libc `ptrace()`/`syscall()` calls), so libc detours never fire:

```
STAGE no injection after 120s (ptrace calls=0, syscall calls=0)
```

**4. The one rootless lever: make the guest dumpable.** A stopped guest thread
parked in a blocking libc syscall (`futex` 202, `clock_nanosleep` 230, `epoll_pwait`
281, ...) is pointed at `prctl(PR_SET_DUMPABLE, 1)` by rewriting `RIP`; its `ret`
lands back on the wrapper's own stack slot, so the thread returns to its caller.
After that, `/proc/<pid>/fd` is owned by the user and `PTRACE_PEEKDATA` works.
`live_inject`'s sibling evidence: the guest's `/proc/<pid>/fd` is owned by the
invoking user (`dr-x------ <user> <user>`), so `PTRACE_PEEKDATA` succeeds.

**5. x86-64 PEEKDATA takes an output pointer.** `ptrace(PTRACE_PEEKDATA, pid, addr,
&word)` — passing `NULL` returns `EFAULT`. This cost an hour; it is the difference
between a working reader and one that reports the dumpable wall.

## The write itself

With memory access open, the stage does not hijack registers. It writes a tiny
call-through stub into zero fill inside the guest image (`guest+0x211226`, a
3.5 KB run of zeros in `.text`) and retargets the **entry of `lua_resume`**
(`guest+0x22e9432`, prologue `55 48 89 e5 41 57`) at it:

```
push rdi..r11, rax           ; preserve the loader's arguments
mov  rdi, <path>             ; exec_hook.so inside scratch
mov  esi, 2                  ; RTLD_NOW
mov  rax, <guest dlopen>
call rax
pop  rax..rdi
<replay the 6 stolen bytes>  ; push rbp; mov rbp,rsp; push r15
jmp  lua_resume+6
```

`lua_resume` is chosen because it is hot (every coroutine resume), it is **not**
one of the two sites `exec_hook.so` itself detours (so no self-conflict), and its
first six bytes end on an instruction boundary. The entry patch is a 5-byte
`jmp rel32` plus one `nop`, written as one aligned 8-byte read-modify-write.

After the hook's own log shows `exec_hook load`, the stage writes the original
8 bytes back and zeroes the cave, so the client is left as it was found.

Because the patched entry is hot, all guest threads are stopped (one `SIGURG`
each) before the patch and before the restore; their stops queue on the tracer,
which is parked inside the stage's signal handler.

## Status

**[LIVE, once]** the whole chain ran: hook dlopened into the running guest,
`LISTEN 127.0.0.1:6767`, jobs served, client alive.

```
STAGE guest pid=3 base=0x7f4f5ec9f000 libc=0x7f5080a00000 dlopen=0x7f5080a98380
STAGE patched lua_resume guest+0x22e9432 -> cave guest+0x211226
# exec_hook.log
==== exec_hook load pid=3
pid=3 base=0x7ff62e0dd000 armed load=0 exec=-1 probe=-1 (mode 105)
LISTEN 127.0.0.1:6767
```

**Reliability is not there yet.** Two known failure modes:

- **prctl hijack misses.** It only lands when the stopped thread is parked in a
  wrapper (`futex`/`clock_nanosleep`). When it misses, the stage keeps hunting;
  `STAGE pointed thread at prctl(...)` lines without a following `peek` success
  mean the guest is still non-dumpable.
- **Patch race.** If a guest thread is executing the first six bytes of
  `lua_resume` while the write lands, it decodes a half-written instruction and
  the client dies. Stopping every thread first narrows this to threads created or
  in uninterruptible sleep during the window.

Until both are deterministic, `Inject (preload)` in `rbxexec` is the shipping
path and `Inject (live)` is the experimental one.

## Files

| file | role |
|---|---|
| `exec/live_inject.c` → `live_inject` | attach + remote `dlopen` into a dumpable process; `--launch` keeps the target a descendant so `kernel.yama.ptrace_scope=1` allows the attach; publishes guest image/libc bases for the stage |
| `exec/sup_stage.c` → `sup_stage.so` | runs inside the Sober supervisor: finds the guest among its traced children, opens dumpable, patches `lua_resume`, waits for the hook, restores |
| `scratch/inject_targets` | `guest_base libc_base` in hex, written by `live_inject` (the sandbox denies `/proc/<guest>/maps` to the stage) |
| `scratch/sup_stage.log` | stage log |
