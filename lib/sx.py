#!/usr/bin/env python3
"""sx — send a Lua script (or inline code) to the running Noa hook and print the reply."""
import os
import socket
import struct
import subprocess
import sys
import tempfile
import time
from pathlib import Path

SOBER = Path(__file__).resolve().parent.parent
SCRIPTS = SOBER / "scripts"
WORK = SOBER / "work"
LOGS = SOBER / "logs"
SCRATCH = SOBER / "home/.var/app/org.vinegarhq.Sober/scratch"
CONSOLE = SCRATCH / "exec_console.log"
COMPILER = SOBER / "lib/hook/luau_compile"
HOST, PORT = "127.0.0.1", 6767


def die(msg, code=1):
    print("sx: " + msg, file=sys.stderr)
    sys.exit(code)


def resolve_script(name):
    cands = [Path(name), Path(name + ".lua"), SCRIPTS / name, SCRIPTS / (name + ".lua")]
    for c in cands:
        if c.is_file():
            return c.resolve()
    die(f"script not found: {name} (searched cwd and {SCRIPTS})")


def compile_source(source_path, out_path):
    if not COMPILER.is_file():
        die(f"compiler missing: {COMPILER} — run install.sh")
    r = subprocess.run([str(COMPILER), str(source_path), str(out_path)],
                       capture_output=True, text=True)
    if r.returncode != 0 or not Path(out_path).is_file():
        die("compile failed: " + (r.stderr or r.stdout or "unknown error"))
    return Path(out_path).read_bytes()


def send_chunk(bytecode, timeout=10.0):
    s = socket.create_connection((HOST, PORT), timeout=timeout)
    try:
        s.sendall(struct.pack("<I", len(bytecode)) + bytecode)
        hdr = b""
        while len(hdr) < 4:
            b = s.recv(4 - len(hdr))
            if not b:
                return None
            hdr += b
        n = struct.unpack("<I", hdr)[0]
        data = b""
        while len(data) < n:
            b = s.recv(n - len(data))
            if not b:
                break
            data += b
        return data.decode(errors="replace")
    finally:
        s.close()


def main():
    if len(sys.argv) < 2:
        die("usage: sx -c 'lua code' | sx <script-name|path>", 2)
    if sys.argv[1] == "-c":
        if len(sys.argv) < 3:
            die("code required after -c", 2)
        src_text = sys.argv[2] + "\n"
        name = None
    else:
        src_path = resolve_script(sys.argv[1])
        src_text = src_path.read_text(errors="replace")
        name = src_path.stem
        try:
            rel = src_path.relative_to(SCRIPTS)
            if rel.parts:
                LOGS.mkdir(parents=True, exist_ok=True)
                with open(LOGS / "sx-scripts.log", "a") as f:
                    f.write(f"{int(time.time())}\t{name}\n")
        except ValueError:
            pass

    wrapped = (
        'local __sx_g = game\n'
        'if typeof(__sx_g) == "Instance" and __sx_g.Name == "LuaApp" then print("__SX_WRONGVM__") else\n'
        + src_text +
        '\nend\n'
    )
    WORK.mkdir(parents=True, exist_ok=True)
    with tempfile.TemporaryDirectory(dir=WORK, prefix=".sx.") as td:
        srcp = Path(td) / "src.lua"
        outp = Path(td) / "src.luac"
        srcp.write_text(wrapped)
        bc = compile_source(srcp, outp)

        for _ in range(30):
            mark = CONSOLE.stat().st_size if CONSOLE.exists() else 0
            try:
                reply = send_chunk(bc)
            except OSError as e:
                die(f"hook offline on {HOST}:{PORT} ({e})")
            if reply is None:
                die("connection closed before a reply")
            time.sleep(0.15)
            new = ""
            if CONSOLE.exists():
                with open(CONSOLE, "rb") as f:
                    f.seek(mark)
                    new = f.read().decode(errors="replace")
            if "__SX_WRONGVM__" in new:
                time.sleep(0.25)
                continue
            print(reply.rstrip())
            sys.exit(0 if reply.lstrip().startswith("OK") else 1)
        die("could not land on the game VM (is a game running?)")


if __name__ == "__main__":
    main()
