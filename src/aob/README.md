# aob — offset dumper for `libroblox.so`

The executor used to hardcode RVAs (`luau_load 0x22e4b72`, `lua_newthread
0x22e24d7`, …). Those move on every Roblox build. This tool finds them from
**AOB signatures** instead, follows RIP-relative and `call rel32` operands,
extracts the `lua_State` struct offsets, and writes a build-keyed profile:

```
exec/profiles/<build-id>.json
```

## Why AOB

Each signature is a byte pattern with `??` wildcards for anything a relink can
change: RIP displacements, `call` targets, stack-frame sizes, struct offsets.
The fixed bytes are the parts that stay stable across weekly builds. A pattern
that matches once, at an executable address, is almost certainly the right
function; a pattern that matches twice is reported as ambiguous and must be
checked with `--scan`.

## Use

```sh
# current installed APK (Sober's package dir)
python3 tools/aob/aob_dump.py

# an already-extracted image
python3 tools/aob/aob_dump.py --so /path/libroblox.so

# a different APK
python3 tools/aob/aob_dump.py --apk /path/split_config.x86_64.apk

# debug one signature: every hit and its resolved target
python3 tools/aob/aob_dump.py --scan luau_load

# compare a new dump against the previous profile
python3 tools/aob/aob_dump.py --verify exec/profiles/<old>.json
```

The tool prints the build ID, SHA-256, every resolved RVA, the struct offsets,
and writes the profile. If any signature has no match it prints `FAILURES` and
**does not write** a profile — better a clear failure than a half-correct hook.

## What it resolves

| name | how |
|---|---|
| `luau_load` | direct prologue + body pattern |
| `lua_resume` | direct prologue + `GG+0x678` callback pattern |
| `lua_newthread` | direct prologue + thread-push pattern |
| `luau_execute` | direct prologue + interpreter entry pattern |
| `lua_newstate` | direct prologue + allocator-call pattern |
| `allocator` | direct small `lua_Alloc` thunk |
| `luaE_newthread` | direct prologue (used for the struct) |
| `stack_init` | direct prologue (used for the struct) |
| `dispatch_table` | `lea r12, [rip+disp]` inside `luau_execute`, validated as data |

Struct offsets come from the matched `luaE_newthread` (`global`, `gt`,
`sizeof(lua_State)`) and `stack_init` (`ci`, `stack`, `top`, `base`,
`stack_last`, `size_ci`, `stacksize`). The extraction is best-effort; the
profile's `notes` says which fields were missing.

## After a Roblox update

1. Launch Sober once so it downloads the new APK (the package lives at
   `~/.var/app/org.vinegarhq.Sober/data/sober/packages/x86_64/com.roblox.client/`).
2. Run `python3 tools/aob/aob_dump.py`.
3. If every signature resolves, the new `exec/profiles/<build-id>.json` is
   written. The executor will pick it up when it grows a profile loader.
4. If a signature stopped matching, run `--scan <name>` on the new image. The
   code around the old function is usually intact; adjust the wildcards, not the
   fixed bytes.
5. `luau_compile` is still pinned to the Luau revision in `/tmp/opencode/luau`.
   If the new build bumps the bytecode/type version (`0e 03`), update that
   source snapshot and rebuild `luau_compile` as well.

## Signature format

`signatures.json`:

```json
{ "name": "luau_load", "kind": "direct", "pattern": "55 48 89 E5 …" }
{ "name": "dispatch_table", "kind": "lea", "resolve_at": 6,
  "validate": "data", "pattern": "0F B6 3A 4C 8D 25 …" }
```

- `??` — any byte.
- `kind: direct` — the match address is the target.
- `kind: lea` / `rel32` — `resolve_at` is the offset of the signed disp32 inside
  the pattern; target = `match + resolve_at + 4 + disp`.
- `validate: data` — require the target in a non-executable section.

On build `00ce2627...` the anchors resolved to the old executor RVAs
(`luau_load 0x22e4b72`, `lua_newthread 0x22e24d7`, `lua_resume 0x22e9432`,
`luau_execute 0x320596a`, `dispatch_table 0x6a309e0`). On the 2026-12-18 build
`13370089...` they resolve to `0x245547a`, `0x2452f1c`, `0x245b857`, `0x353e836`
and `0x6f15f60` respectively. Always regenerate the profile after a client
update; `exec/build.sh` copies it into Scratch.

## Capability gate anchors

The profile also carries six `cap_*` RVAs used by the hook's optional
`gate_mode = 2` bypass: four void gate entries (`cap_raise`, `cap_gate_inst`,
`cap_gate_parallel`, `cap_gate_vm`) and two branch sites inside the Instance
method dispatcher (`cap_method_branch1`, `cap_method_branch2`). Each resolves
directly from `signatures.json`; the hook adds the guest base before use and
validates the expected prologue/branch byte before patching.
