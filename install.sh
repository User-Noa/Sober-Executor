#!/usr/bin/env bash
# ============================================================
#  Noa Cheat — one-shot installer for Linux (Arch / Debian / Fedora ...)
#  - installs flatpak + Sober (Roblox on Linux)
#  - builds the executor hook from source
#  - resolves Roblox offsets for the installed client
#  - configures performance + settings + scripts
# ============================================================
set -euo pipefail

ROOT="$(cd "$(dirname "$(readlink -f "${BASH_SOURCE[0]}")")" && pwd -P)"
BIN="$ROOT/bin"
HOOK="$ROOT/lib/hook"
SCRATCH="$ROOT/home/.var/app/org.vinegarhq.Sober/scratch"
APK="$ROOT/home/.var/app/org.vinegarhq.Sober/data/sober/packages/x86_64/com.roblox.client/split_config.x86_64.apk"
LUAU="${LUAU_SRC:-$ROOT/work/luau}"
RED=$'\e[31m'; GRN=$'\e[32m'; YEL=$'\e[33m'; PUR=$'\e[38;5;97m'; CYN=$'\e[36m'; RST=$'\e[0m'

say()  { printf '%s[Noa]%s %s\n' "$PUR" "$RST" "$*"; }
step() { printf '\n%s==>%s %s\n' "$GRN" "$RST" "$*"; }
warn() { printf '%s[!]%s %s\n' "$YEL" "$RST" "$*"; }
die()  { printf '%s[x]%s %s\n' "$RED" "$RST" "$*" >&2; exit 1; }

export PATH="$BIN:$PATH"

sudo_run() {
  if [[ $EUID -eq 0 ]]; then "$@"
  elif sudo -n true 2>/dev/null; then sudo "$@"
  elif [[ -t 0 ]]; then sudo "$@"
  else return 1; fi
}

# ---------------------------------------------------------------- prerequisites
install_pkgs() {
  local missing=()
  for c in flatpak git python3 g++ cmake make curl nm ss; do
    command -v "$c" >/dev/null 2>&1 || missing+=("$c")
  done
  [[ ${#missing[@]} -eq 0 ]] && return 0
  warn "missing tools: ${missing[*]} — installing them now (needs sudo)"
  if command -v pacman >/dev/null 2>&1; then
    sudo_run pacman -S --needed --noconfirm flatpak git python3 gcc cmake make curl iproute2 binutils
  elif command -v apt-get >/dev/null 2>&1; then
    sudo_run apt-get update
    sudo_run apt-get install -y flatpak git python3 g++ cmake make curl iproute2 binutils
  elif command -v dnf >/dev/null 2>&1; then
    sudo_run dnf install -y flatpak git python3 gcc-c++ cmake make curl iproute binutils
  elif command -v zypper >/dev/null 2>&1; then
    sudo_run zypper --non-interactive install flatpak git python3 gcc-c++ cmake make curl iproute2 binutils
  else
    die "unknown package manager — install manually: flatpak git python3 g++ cmake make curl iproute2 binutils"
  fi
}

step "1/7 Checking prerequisites"
install_pkgs
for c in flatpak git python3 g++ cmake make curl nm ss; do
  command -v "$c" >/dev/null 2>&1 || die "missing required tool: $c"
done
say "all prerequisites present."

# ---------------------------------------------------------------- sandbox home
step "2/7 Preparing sandbox (~/Sober layout)"
mkdir -p "$ROOT"/{home,logs,work,state,tmp,lib/hook/profiles}
[[ -f "$ROOT/state/baseline/pacman.txt" ]] || "$BIN/sbx-init" >/dev/null 2>&1 || true
say "sandbox root: $ROOT"

# ---------------------------------------------------------------- flatpak + Sober
step "3/7 Installing Sober via Flatpak (inside sandbox)"
if "$BIN/sbx" flatpak info --user org.vinegarhq.Sober >/dev/null 2>&1; then
  say "Sober already installed."
else
  "$BIN/sbx" flatpak remote-add --user --if-not-exists flathub https://dl.flathub.org/repo/flathub.flatpakrepo
  "$BIN/sbx" flatpak install --user -y flathub org.vinegarhq.Sober
fi
if ! "$BIN/sbx" flatpak info --user org.freedesktop.Platform.GL.default//26.08 >/dev/null 2>&1; then
  say "installing Mesa/Vulkan runtime extension..."
  "$BIN/sbx" flatpak install --user -y flathub org.freedesktop.Platform.GL.default//26.08 || \
    warn "GL extension install failed — if you use NVIDIA, install the matching GL.nvidia extension later."
fi
say "Sober + graphics runtime ready."

# ---------------------------------------------------------------- build luau
step "4/7 Building Luau compiler (for bytecode + shim)"
if [[ ! -f "$LUAU/CMakeLists.txt" ]]; then
  mkdir -p "$ROOT/work"
  git clone --depth 1 https://github.com/luau-lang/luau.git "$LUAU"
fi
if [[ ! -f "$LUAU/build/libLuau.Compiler.a" ]]; then
  cmake -S "$LUAU" -B "$LUAU/build" -DCMAKE_BUILD_TYPE=Release \
        -DLUAU_BUILD_CLI=OFF -DLUAU_BUILD_TESTS=OFF -DLUAU_BUILD_WEB=OFF >/dev/null
  cmake --build "$LUAU/build" --target Luau.Compiler Luau.Bytecode Luau.Ast Luau.Common -j"$(nproc)" >/dev/null
fi
g++ -O2 -Wall -Wextra -o "$HOOK/luau_compile" "$ROOT/src/hook/luau_compile.cpp" \
  -isystem "$LUAU/Ast/include" -isystem "$LUAU/Common/include" \
  -isystem "$LUAU/Compiler/include" -isystem "$LUAU/VM/include" \
  -isystem "$LUAU/Bytecode/include" -L"$LUAU/build" \
  -lLuau.Compiler -lLuau.Bytecode -lLuau.Ast -lLuau.Common
chmod +x "$HOOK/luau_compile"
"$HOOK/luau_compile" "$ROOT/src/hook/shim.lua" "$HOOK/shim.luac" >/dev/null
say "luau_compile + shim.luac built."

# ---------------------------------------------------------------- first run / login
step "5/7 First launch (Roblox client download + login)"
if [[ ! -f "$APK" ]]; then
  say "No Roblox APK yet — launching Sober so it can download itself."
  say "Log in to your Roblox account in the window, wait for the Home screen."
  mkdir -p "$ROOT/logs"
  nohup setsid "$BIN/sbx" flatpak run org.vinegarhq.Sober > "$ROOT/logs/sober-firstrun.log" 2>&1 < /dev/null &
  printf '%s' "waiting for Roblox APK download "
  for _ in $(seq 1 300); do
    [[ -f "$APK" ]] && break
    printf '.'
    sleep 2
  done
  echo
  if [[ ! -f "$APK" ]]; then
    warn "APK not found yet. When Sober has finished downloading Roblox + you logged in,"
    warn "press ENTER here to continue (or Ctrl-C and re-run ./install.sh later)."
  fi
  read -r -p "Press ENTER once you are logged in and see the Sober home screen... " _ || true
  pkill -x Main 2>/dev/null || true
  pkill -x sober 2>/dev/null || true
  sleep 2
  pkill -9 -x Main 2>/dev/null || true
  pkill -9 -x sober 2>/dev/null || true
  [[ -f "$APK" ]] || die "Roblox APK still missing — run ./install.sh again after Sober finished downloading."
else
  say "Roblox APK already present — skipping login step."
fi

# ---------------------------------------------------------------- offsets + hook
step "6/7 Resolving offsets + building executor hook"
mkdir -p "$ROOT/work" "$HOOK/profiles"
python3 "$ROOT/src/aob/aob_dump.py" --apk "$APK" --out "$ROOT/work/profile.json" | tail -n +1
BUILD_ID="$(python3 - "$ROOT/work/profile.json" <<'PY'
import json, sys
print(json.load(open(sys.argv[1]))["build_id"])
PY
)"
[[ -n "$BUILD_ID" ]] || die "failed to read build id from profile"
cp -f "$ROOT/work/profile.json" "$HOOK/profiles/$BUILD_ID.json"
cp -f "$ROOT/work/profile.ini" "$HOOK/profiles/$BUILD_ID.ini"
say "profile: $BUILD_ID"

cat > "$ROOT/work/exec_hook.map" <<'MAP'
{
  global:
    sendto; sendmsg; connect; bind; eglSwapBuffers; sigaction; pthread_create; pthread_setname_np;
  local: *;
};
MAP
g++ -shared -fPIC -O2 -Wall -Wextra -fno-exceptions -fno-rtti \
  -fvisibility=hidden -Wl,--exclude-libs,ALL \
  -Wl,--version-script="$ROOT/work/exec_hook.map" \
  -static-libstdc++ -static-libgcc \
  -isystem "$LUAU/Ast/include" -isystem "$LUAU/Common/include" \
  -isystem "$LUAU/Compiler/include" -isystem "$LUAU/Bytecode/include" \
  -o "$HOOK/exec_hook.so" "$ROOT/src/hook/exec_hook.cpp" \
  -L"$LUAU/build" -lLuau.Compiler -lLuau.Bytecode -lLuau.Ast -lLuau.Common -lpthread
EXTRA=$(( nm -D --defined-only "$HOOK/exec_hook.so" | awk '{print $3}' | grep -vxE 'bind|connect|eglSwapBuffers|sendmsg|sendto|pthread_create|pthread_setname_np|sigaction' || true ) | wc -l)
[[ "$EXTRA" == "0" ]] || die "hook exports unexpected symbols"
say "exec_hook.so built and symbol-checked."

# ---------------------------------------------------------------- settings + files
step "7/7 Applying settings + finishing"
[[ -f "$ROOT/games.tsv" ]] || : > "$ROOT/games.tsv"
"$BIN/sober-settings" || true
mkdir -p "$SCRATCH/profiles"
cp -f "$HOOK/exec_hook.so" "$SCRATCH/exec_hook.so"
cp -f "$HOOK/shim.luac" "$SCRATCH/shim.luac"
cp -f "$HOOK"/profiles/*.ini "$SCRATCH/profiles/" 2>/dev/null || true

cat <<EOF

${GRN}Done!${RST} Noa Cheat is installed in: $ROOT

  ${PUR}Launch normally:${RST}        $ROOT/bin/sober-play
  ${PUR}Save current game:${RST}     $ROOT/bin/sober-play save [name]
  ${PUR}Join a saved game:${RST}     $ROOT/bin/sober-play "<name>"
  ${PUR}Run a Lua script:${RST}      $ROOT/bin/sx <script-name>     (scripts live in $ROOT/scripts)
  ${PUR}Inline Lua:${RST}            $ROOT/bin/sx -c 'print(game.PlaceId)'
  ${PUR}Help:${RST}                  $ROOT/bin/sober-play --help

  After a Roblox update, re-run:     cd "$ROOT" && ./install.sh
EOF
