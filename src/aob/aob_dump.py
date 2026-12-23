#!/usr/bin/env python3
"""aob_dump.py — resolve the Luau VM offsets in libroblox.so by AOB signatures.

The executor used to hardcode RVAs. This scans the current client image with
wildcard byte patterns, follows RIP-relative/call displacements, extracts the
lua_State struct offsets, and writes a build-keyed profile that the executor can
load instead of recompiling.

Usage:
  ./aob_dump.py                          # find the installed APK, extract, dump
  ./aob_dump.py --so /path/libroblox.so
  ./aob_dump.py --apk /path/split_config.x86_64.apk
  ./aob_dump.py --scan luau_load         # print every hit, don't write
  ./aob_dump.py --out /path/profile.json
  ./aob_dump.py --verify exec/profiles/<build>.json

Output: a JSON profile with `rva`, `struct`, and `opcode` sections.
"""

from __future__ import annotations

import argparse
import datetime as _dt
import hashlib
import json
import os
import struct
import sys
import zipfile
from pathlib import Path

HERE = Path(__file__).resolve().parent
SIGNATURES = HERE / "signatures.json"
DEFAULT_APK = Path.home() / (
    ".var/app/org.vinegarhq.Sober/data/sober/packages/x86_64/"
    "com.roblox.client/split_config.x86_64.apk"
)
DEFAULT_SO = Path("/tmp/opencode/aob_libroblox.so")

PT_LOAD = 1
PT_NOTE = 4
SHT_NOBITS = 8
SHF_EXECINSTR = 0x4
SHF_WRITE = 0x1


def _u16(d, o): return struct.unpack_from("<H", d, o)[0]
def _u32(d, o): return struct.unpack_from("<I", d, o)[0]
def _u64(d, o): return struct.unpack_from("<Q", d, o)[0]
def _i32(d, o): return struct.unpack_from("<i", d, o)[0]


class Elf:
    def __init__(self, data: bytes, path: Path):
        self.data = data
        self.path = path
        if data[:4] != b"\x7fELF" or data[4] != 2 or data[5] != 1:
            raise ValueError("not a little-endian ELF64")
        self.e_phoff = _u64(data, 0x20)
        self.e_phentsize = _u16(data, 0x36)
        self.e_phnum = _u16(data, 0x38)
        self.e_shoff = _u64(data, 0x28)
        self.e_shentsize = _u16(data, 0x3A)
        self.e_shnum = _u16(data, 0x3C)
        self.e_shstrndx = _u16(data, 0x3E)
        self.sections = []
        shstr = b""
        if self.e_shnum:
            sh = self._section(self.e_shstrndx)
            shstr = data[sh["off"]: sh["off"] + sh["size"]]
        for i in range(self.e_shnum):
            s = self._section(i)
            name = shstr[s["name_off"]: shstr.find(b"\0", s["name_off"])].decode(
                "utf-8", "replace"
            ) if shstr else ""
            s["name"] = name
            self.sections.append(s)
        self.segments = []
        for i in range(self.e_phnum):
            o = self.e_phoff + i * self.e_phentsize
            self.segments.append({
                "type": _u32(data, o),
                "flags": _u32(data, o + 4),
                "off": _u64(data, o + 8),
                "vaddr": _u64(data, o + 16),
                "filesz": _u64(data, o + 32),
                "memsz": _u64(data, o + 40),
            })
        self.build_id = self._build_id()

    def _section(self, i):
        o = self.e_shoff + i * self.e_shentsize
        return {
            "name_off": _u32(self.data, o),
            "type": _u32(self.data, o + 4),
            "flags": _u64(self.data, o + 8),
            "addr": _u64(self.data, o + 16),
            "off": _u64(self.data, o + 24),
            "size": _u64(self.data, o + 32),
        }

    def _build_id(self) -> str:
        for seg in self.segments:
            if seg["type"] != PT_NOTE:
                continue
            p = seg["off"]
            end = p + seg["filesz"]
            while p + 12 <= end:
                namesz = _u32(self.data, p)
                descsz = _u32(self.data, p + 4)
                ntype = _u32(self.data, p + 8)
                p += 12
                name = self.data[p:p + namesz]
                p += (namesz + 3) & ~3
                desc = self.data[p:p + descsz]
                p += (descsz + 3) & ~3
                if ntype == 3 and name.rstrip(b"\0") == b"GNU":
                    return desc.hex()
        return ""

    def section(self, name):
        for s in self.sections:
            if s["name"] == name:
                return s
        return None

    def vaddr_to_off(self, vaddr: int):
        for s in self.sections:
            if s["type"] == SHT_NOBITS:
                continue
            if s["addr"] <= vaddr < s["addr"] + s["size"]:
                return s["off"] + (vaddr - s["addr"])
        for seg in self.segments:
            if seg["type"] == PT_LOAD and seg["vaddr"] <= vaddr < seg["vaddr"] + seg["filesz"]:
                return seg["off"] + (vaddr - seg["vaddr"])
        return None

    def off_to_vaddr(self, off: int):
        for s in self.sections:
            if s["type"] == SHT_NOBITS:
                continue
            if s["off"] <= off < s["off"] + s["size"]:
                return s["addr"] + (off - s["off"])
        for seg in self.segments:
            if seg["type"] == PT_LOAD and seg["off"] <= off < seg["off"] + seg["filesz"]:
                return seg["vaddr"] + (off - seg["off"])
        return None

    def read(self, vaddr: int, n: int):
        off = self.vaddr_to_off(vaddr)
        if off is None:
            return None
        return self.data[off: off + n]

    def exec_ranges(self):
        return [(s["addr"], s["addr"] + s["size"]) for s in self.sections
                if s["flags"] & SHF_EXECINSTR and s["size"]]

    def data_ranges(self):
        return [(s["addr"], s["addr"] + s["size"]) for s in self.sections
                if s["type"] != SHT_NOBITS and not (s["flags"] & SHF_EXECINSTR)]


def parse_pattern(text: str):
    out = []
    for part in text.split():
        if part in ("??", "**"):
            out.append(None)
        else:
            out.append(int(part, 16))
    return out


def scan(elf: Elf, pattern):
    """Return every vaddr where the wildcard pattern matches, using the longest
    fixed run to drive a fast bytes.find loop."""
    text = elf.section(".text")
    if not text:
        raise SystemExit("no .text section")
    data = elf.data
    start, end = text["off"], text["off"] + text["size"]
    p = parse_pattern(pattern)
    best_len = best_at = 0
    run_len = 0
    for i, v in enumerate(p):
        if v is None:
            if run_len > best_len:
                best_len, best_at = run_len, i - run_len
            run_len = 0
        else:
            run_len += 1
    if run_len > best_len:
        best_len, best_at = run_len, len(p) - run_len
    needle = bytes(p[best_at: best_at + best_len])
    hits = []
    pos = start
    while True:
        pos = data.find(needle, pos, end)
        if pos < 0:
            break
        base = pos - best_at
        if base >= start and base + len(p) <= end:
            if all(v is None or data[base + j] == v for j, v in enumerate(p)):
                hits.append(elf.off_to_vaddr(base))
        pos += 1
    return hits


def resolve(elf: Elf, entry, match_vaddr: int):
    kind = entry.get("kind", "direct")
    if kind == "direct":
        return match_vaddr
    at = match_vaddr + int(entry["resolve_at"])
    raw = elf.read(at, 4)
    if raw is None or len(raw) < 4:
        return None
    disp = struct.unpack("<i", raw)[0]
    return at + 4 + disp


def validate(elf: Elf, entry, target: int):
    if target is None:
        return False, "unresolved"
    if entry.get("validate") == "data":
        ok = any(lo <= target < hi for lo, hi in elf.data_ranges())
        return ok, "" if ok else "target is not in a data section"
    ok = any(lo <= target < hi for lo, hi in elf.exec_ranges())
    return ok, "" if ok else "target is not in an executable section"


def u8_at(elf, vaddr):
    b = elf.read(vaddr, 1)
    return b[0] if b else None


def extract_struct(elf: Elf, luaE: int, stack_init: int):
    """Best-effort offsets from luaE_newthread and stack_init."""
    out = {}
    notes = []
    # luaE_newthread: L1->global = L->global, then L1->gt = L->gt.
    blob = elf.read(luaE, 0x200) or b""
    for i in range(len(blob) - 4):
        if blob[i:i+3] == b"\x49\x89\x46":  # mov [r14+disp8], rax
            out["l_global"] = blob[i+3]
            break
    for i in range(len(blob) - 9):
        # disp8: mov rax,[rbx+disp8]; mov [r14+disp8],rax
        if blob[i:i+3] == b"\x48\x8b\x43" and blob[i+4:i+7] == b"\x49\x89\x46":
            d1, d2 = blob[i+3], blob[i+7]
            if d1 == d2:
                out["l_gt"] = d1
                break
        # disp32: mov rax,[rbx+disp32]; mov [r14+disp32],rax
        if blob[i:i+3] == b"\x48\x8b\x83" and blob[i+7:i+10] == b"\x49\x89\x86":
            d1 = struct.unpack_from("<i", blob, i + 3)[0]
            d2 = struct.unpack_from("<i", blob, i + 10)[0]
            if d1 == d2 and d1 >= 0:
                out["l_gt"] = d1
                break
    for i in range(len(blob) - 9):
        if blob[i:i+1] == b"\xbe" and blob[i+5:i+6] == b"\xb9":
            v = struct.unpack_from("<i", blob, i + 2)[0]
            if 0 < v <= 0x1000:
                out["lua_state_size"] = v
                break

    # stack_init: stores in the canonical order.
    blob = elf.read(stack_init, 0x240) or b""
    rax_stores = []
    rcx_stores = []
    rdx_stores = []
    imm_stores = []
    for i in range(len(blob) - 4):
        if blob[i:i+3] == b"\x48\x89\x43":
            rax_stores.append(blob[i+3])
        elif blob[i:i+3] == b"\x48\x89\x4b":
            rcx_stores.append(blob[i+3])
        elif blob[i:i+3] == b"\x48\x89\x53":
            rdx_stores.append((i, blob[i+3]))
        elif blob[i:i+3] == b"\x48\x89\x93":
            rdx_stores.append((i, struct.unpack_from("<i", blob, i + 3)[0]))
        elif blob[i:i+2] == b"\xc7\x43":
            imm_stores.append((blob[i+2], struct.unpack_from("<i", blob, i + 3)[0]))
        elif blob[i:i+2] == b"\xc7\x83" and i + 10 <= len(blob):
            disp = struct.unpack_from("<i", blob, i + 2)[0]
            imm = struct.unpack_from("<i", blob, i + 6)[0]
            imm_stores.append((disp, imm))
    if len(rax_stores) >= 3:
        out["l_base_ci"] = rax_stores[0]
        out["l_ci"] = rax_stores[1]
        out["l_end_ci"] = rax_stores[2]
        out["l_stack"] = rax_stores[3] if len(rax_stores) >= 4 else rax_stores[2]
    if rcx_stores:
        out["l_stack_last"] = rcx_stores[0]
    if len(rdx_stores) >= 2:
        rdx_stores.sort()
        out["l_top"] = rdx_stores[0][1]
        out["l_base"] = rdx_stores[1][1]
    for disp, imm in imm_stores:
        if imm == 8 and "l_size_ci" not in out:
            out["l_size_ci"] = disp
        elif "l_size_ci" in out and "l_stacksize" not in out:
            out["l_stacksize"] = disp
    expected = {"l_global", "l_gt", "l_stack", "l_top", "l_base", "l_ci"}
    missing = expected - set(out)
    if missing:
        notes.append("struct extraction missing: " + ", ".join(sorted(missing)))
    size = out.get("lua_state_size")
    if size:
        bad = [k for k, v in out.items()
               if k.startswith("l_") and isinstance(v, int) and not (0 <= v < size)]
        if bad:
            notes.append("struct offsets outside lua_State: " + ", ".join(sorted(bad)))
            out["_struct_valid"] = 0
        else:
            out["_struct_valid"] = 1
    else:
        out["_struct_valid"] = 0 if missing else 1
    return out, notes


def load_signatures(path: Path):
    with open(path) as f:
        return json.load(f)["targets"]


def find_so(path: Path, out: Path) -> Path:
    if path.exists():
        return path
    return out


def extract_apk(apk: Path, out: Path) -> Path:
    out.parent.mkdir(parents=True, exist_ok=True)
    with zipfile.ZipFile(apk) as z:
        with z.open("lib/x86_64/libroblox.so") as src, open(out, "wb") as dst:
            while True:
                chunk = src.read(1 << 20)
                if not chunk:
                    break
                dst.write(chunk)
    return out


def main():
    ap = argparse.ArgumentParser()
    ap.add_argument("--so", type=Path, help="libroblox.so to scan")
    ap.add_argument("--apk", type=Path, default=DEFAULT_APK)
    ap.add_argument("--signatures", type=Path, default=SIGNATURES)
    ap.add_argument("--out", type=Path)
    ap.add_argument("--scan", help="print all hits for one signature name")
    ap.add_argument("--verify", type=Path, help="compare against an existing profile")
    args = ap.parse_args()

    if args.so:
        so = args.so
    elif args.apk.exists():
        so = extract_apk(args.apk, DEFAULT_SO)
        print(f"extracted {args.apk} -> {so}")
    else:
        raise SystemExit(f"no --so and APK not found at {args.apk}")

    elf = Elf(so.read_bytes(), so)
    targets = load_signatures(args.signatures)
    by_name = {t["name"]: t for t in targets}

    if args.scan:
        t = by_name.get(args.scan)
        if not t:
            raise SystemExit(f"unknown signature {args.scan}; have {sorted(by_name)}")
        hits = scan(elf, t["pattern"])
        print(f"{args.scan}: {len(hits)} hit(s)")
        for h in hits:
            print(f"  match 0x{h:x} -> 0x{resolve(elf, t, h):x}")
        return 0

    resolved = {}
    failures = []
    ambiguous = {}
    for t in targets:
        hits = scan(elf, t["pattern"])
        if not hits:
            failures.append(f"{t['name']}: no match")
            continue
        if len(hits) > 1:
            ambiguous[t["name"]] = hits
        target = resolve(elf, t, hits[0])
        ok, why = validate(elf, t, target)
        if not ok:
            failures.append(f"{t['name']}: {why}")
            continue
        resolved[t["name"]] = target

    struct = {}
    notes = []
    if "luaE_newthread" in resolved and "stack_init" in resolved:
        struct, notes = extract_struct(
            elf, resolved["luaE_newthread"], resolved["stack_init"]
        )

    profile = {
        "format": 1,
        "generated": _dt.datetime.now(_dt.timezone.utc).isoformat(),
        "source": str(so),
        "size": len(elf.data),
        "sha256": hashlib.sha256(elf.data).hexdigest(),
        "build_id": elf.build_id,
        "rva": {k: v for k, v in sorted(resolved.items())},
        "rva_hex": {k: f"0x{v:x}" for k, v in sorted(resolved.items())},
        "struct": dict(sorted(struct.items())),
        "opcode": {"multiplier": 227},
        "notes": notes,
    }

    print(f"file      {so}")
    print(f"build id  {elf.build_id or '(none)'}")
    print(f"sha256    {profile['sha256']}")
    for k, v in profile["rva"].items():
        print(f"  {k:<18} 0x{v:x}")
    if struct:
        print("struct")
        for k, v in profile["struct"].items():
            print(f"  {k:<18} 0x{v:x}")
    if ambiguous:
        print("ambiguous (first hit used; verify with --scan):")
        for k, hits in ambiguous.items():
            print(f"  {k}: " + ", ".join(f"0x{h:x}" for h in hits))
    if failures:
        print("FAILURES:")
        for f in failures:
            print("  " + f)

    if args.verify:
        old = json.loads(Path(args.verify).read_text())
        drift = []
        for k, v in profile["rva"].items():
            ov = old.get("rva", {}).get(k)
            if ov is not None and ov != v:
                drift.append(f"{k}: 0x{ov:x} -> 0x{v:x}")
        print("drift:" if drift else "drift: none")
        for d in drift:
            print("  " + d)

    out = args.out
    if out is None:
        key = elf.build_id or profile["sha256"]
        out = HERE.parent.parent / "exec" / "profiles" / f"{key}.json"
    if failures:
        print(f"not writing {out}: resolve failures")
        return 1
    out.parent.mkdir(parents=True, exist_ok=True)
    out.write_text(json.dumps(profile, indent=2) + "\n")

    # Flat key=value form for the C++ hook (no JSON parser inside the client).
    ini = [f"build_id={profile['build_id']}", f"sha256={profile['sha256']}"]
    for k, v in profile["rva"].items():
        ini.append(f"{k}=0x{v:x}")
    for k, v in profile["struct"].items():
        if k.startswith("_") or not isinstance(v, int):
            continue
        ini.append(f"{k}=0x{v:x}")
    ini.append(f"opcode_multiplier={profile['opcode']['multiplier']}")
    ini_path = out.with_suffix(".ini")
    ini_path.write_text("\n".join(ini) + "\n")

    print(f"wrote {out}")
    print(f"wrote {ini_path}")
    return 0


if __name__ == "__main__":
    sys.exit(main())
