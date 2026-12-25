<div align="center">

# 🟣 Sober Executor — Lua Executor for Sober (Roblox on Linux)
**The whole Roblox-on-Linux experience: Sober + external Lua executor + custom Noa cheat menu — installed from zero to hundred with one script.**

[![English](https://img.shields.io/badge/Language-English-purple?style=for-the-badge)](README.md)
[![Persian](https://img.shields.io/badge/Language-Persian-green?style=for-the-badge)](README_fa.md)

<img src="https://img.shields.io/badge/Platform-Linux-4B0082?style=for-the-badge&logo=linux&logoColor=white" />
<img src="https://img.shields.io/badge/Architecture-x86__64-6A0DAD?style=for-the-badge" />
<img src="https://img.shields.io/badge/Engine-Lua-7C3AED?style=for-the-badge" />
<img src="https://img.shields.io/badge/Status-Working-success?style=for-the-badge" />
<img src="https://img.shields.io/badge/Made%20by-Noa-57027D?style=for-the-badge" />

<img src="https://img.shields.io/badge/Tested%20on-Arch%20Linux-1793d1?style=for-the-badge&logo=arch-linux&logoColor=white" />
</div>

---

> [!WARNING]
> 🛑 **Windows users:** wrong planet. This project is **Linux-only** and built around [Sober](https://sober.vinegarhq.org) (Roblox's Android client running natively on Linux via Flatpak). You need **x86_64 Linux**, a **Vulkan-capable GPU** (Intel / AMD / NVIDIA), and ~2 GB of disk.

---

## 🔥 What is this?

**Noa Cheat** turns a clean Linux machine into a fully working Roblox-with-executor setup:

- **Installs Sober** (Roblox on Linux) inside a completely isolated sandbox directory (`home/` inside the project) — your real `~/.config`, `~/.local` and `~/.var` stay untouched.
- **Builds and injects an external Lua executor** into the Roblox client (`exec_hook.so` preloaded inside the Flatpak sandbox). Scripts execute on the game's own Lua VM with the client's globals.
- **Ships "Noa"** — a themed fork of [Infinite Yield](https://github.com/EdgeIY/infiniteyield) in an **Obsidian + Royal Purple (`#57027D`)** look, with all branding replaced by **Noa Cheat**.
- **Auto-joins your saved games** via deep-link and **auto-loads your scripts** per game.
- **Locks performance & settings** (performance CPU governor, closes heavy apps, FPS unlocked, lowest graphics, fullscreen, camera toggle, sensitivity, volume) on every launch.
- **Resolves its own offsets** from the installed Roblox client with AOB signature scanning — survives Roblox updates after a re-run of `./install.sh`.

---

## ✨ Features

### 🧠 Lua Executor
- Runs **full Lua scripts** through the actual Roblox VM (`lua_newthread` → `luau_load` → `lua_resume` on the client's Lua thread)
- Stock-Lua compiler host side + **wire opcode remapping** (`op * 227 & 0xff`) for the client's permuted opcode table
- **Capability gate bypass** (transient, no permanent text patch) so scripts can touch `Players`, `Workspace`, `CoreGui` stubs, `UserSettings`, `Instance.new`, etc.
- API surface: `loadstring`, `HttpGet`, `getgenv`, `getrawmetatable`, `setrawmetatable`, `hookmetamethod`, `hookfunction`, `getscriptbytecode`, `getloadedmodules`, `getconnections`, `getnilinstances`, file I/O, `lz4`, `crypt` hashes, `Instance` proxy, custom `game` proxy… (via the shim)
- **Noa menu** (`scripts/Noa.lua`) — ~250 commands from Infinite Yield, obsidian/purple theme, floating mobile button removed, desktop mode forced

### 🎮 Game Manager — `sober-play`
- Save the current game (PlaceId + real title from Roblox API + scripts you ran this session)
- Direct-join any saved game: `sober-play "Climb Scary Worm Tower 3"`
- Per-game **autoload list**: `sober-play add <game> <script>` / `del`
- Loader auto-starts **Noa** + each game's extra scripts after joining
- One command to stop, clean caches, or list everything

### ⚡ Performance Mode
- Closes heavy background apps (Firefox, Chromium, Telegram, Discord, Spotify, Steam, VLC, OBS…)
- Sets all CPU cores to the `performance` governor (when sudo is available)
- `renice -10` on Sober/Main
- Roblox FFlags: `DFIntTaskSchedulerTargetFps = 9999`, `FFlagDebugGraphicsPreferVulkan = true`
- Roblox settings applied both in `GlobalBasicSettings_13.xml` and **live** via `UserSettings` after joining:
  `MouseSensitivity = 0.25`, `ComputerCameraMovementMode = CameraToggle`, `GraphicsOptimizationMode = Performance`, `GraphicsQualityLevel = 1`, `FramerateCap = -1`, `Fullscreen = true`, `MasterVolume = 0.5`
- Settings are re-applied on **every** launch (even if the client was killed)

### 🔒 Isolation
- Sandboxed fake `$HOME` → Flatpak data, Roblox APKs, login cookies, settings, executor scratch: all inside the project folder
- No system packages installed except build tools + `flatpak` (if missing)
- One `rm -rf` removes everything

---

## 🛠️ Prerequisites

- **x86_64 Linux** (Arch/Manjaro, Ubuntu/Debian/Mint, Fedora, openSUSE…)
- CPU with **SSE4.1** (any CPU from the last decade)
- **Vulkan-capable GPU** + current Mesa drivers (Intel HD 5500 works)
- ~2 GB free disk, working internet
- `flatpak`, `git`, `python3`, `g++`, `cmake`, `make`, `curl` — the installer installs them for you if missing

> [!NOTE]
> Tested on **Arch Linux** with Hyprland + Wayland, Intel HD Graphics 5500 (Mesa 26.x, Vulkan). Works on X11 too.

---

## 🚀 Installation (from zero to hundred)

```bash
git clone https://github.com/User-Noa/Sober-Executor.git
cd Sober-Executor
chmod +x install.sh
./install.sh
```

`install.sh` does **everything** for you:

1. Installs missing prerequisites with your package manager (`pacman` / `apt` / `dnf` / `zypper`)
2. Creates the isolated sandbox (`home/`, `lib/`, `scripts/`, `logs/`, …)
3. Installs **Sober** + the Mesa/Vulkan Flatpak runtime extensions inside the sandbox
4. Clones and builds **Lua** (compiler libraries + `luau_compile`)
5. Launches Sober once so it downloads Roblox — **you log in to your Roblox account** (one time, cookies persist inside the sandbox)
6. Extracts `libroblox.so` from the installed APK, resolves every VM/capability offset via **AOB signatures** (`src/aob/aob_dump.py`), writes the build profile
7. Builds and symbol-checks `exec_hook.so`, copies it + shim + profile into the sandbox, applies settings

> During step 5, log in inside the Sober window, wait for the **Home** screen, then press **ENTER** in the terminal. The installer closes Sober, finishes the build, and prints the ready banner.

### Manual dependencies (if you prefer)

| Distro | Command |
|---|---|
| **Arch / Manjaro** | `sudo pacman -S --needed flatpak git python3 gcc cmake make curl iproute2 binutils` |
| **Ubuntu / Debian / Mint** | `sudo apt install flatpak git python3 g++ cmake make curl iproute2 binutils` |
| **Fedora** | `sudo dnf install flatpak git python3 gcc-c++ cmake make curl iproute binutils` |
| **openSUSE** | `sudo zypper install flatpak git python3 gcc-c++ cmake make curl iproute2 binutils` |

Then just run `./install.sh` — it skips what is already installed.

---

## 🕹️ Usage

All commands live in `bin/`. You can add them to `PATH` or just call them relatively.

### Play

```bash
./bin/sober-play                       # open Sober normally (home screen)
./bin/sober-play "Climb Scary Worm Tower 3"   # direct-join a saved game (auto-loads Noa + game scripts)
./bin/sober-play --no-cheat "Game"     # join without loading Noa
./bin/sober-play --no-boost "Game"     # skip closing apps / governor
./bin/sober-play stop                  # close the client
./bin/sober-play clean                 # purge safe caches (game cache, crash dumps, temp files)
./bin/sober-play --help                # full help with examples
```

### Save & manage games

```bash
./bin/sober-play save                  # save the game you are currently in (auto real title)
./bin/sober-play save "My Tower"       # save with a custom name
./bin/sober-play list                  # saved games + their autoload scripts
./bin/sober-play add "My Tower" Esp    # auto-load scripts/Esp.lua with this game next time
./bin/sober-play del "My Tower" Esp
./bin/sober-play rm "My Tower"
```

While in a saved game, every script you run with `sx <name>` is recorded for the session, so **`sober-play save` captures your autoload list automatically** — no manual `add` needed for scripts you actually ran.

### Execute Lua

```bash
./bin/sx Noa                                    # load the Noa cheat menu (from scripts/Noa.lua)
./bin/sx MyScript                               # any scripts/MyScript.lua
./bin/sx -c 'print(game.PlaceId)'               # inline Lua
./bin/sx -c 'local g=getgenv(); print(type(g.execCmd))'
```

`print()` output goes to:
- `logs/sober-inject.log` (the client log; grep `CreatorOutput`)
- `home/.var/app/org.vinegarhq.Sober/scratch/exec_console.log` (clean executor console)

In-game the **Noa menu** opens with the **`;`** key in the command bar (type `;help`, `;fly`, `;esp`, `;speed 100`… or use the window). No floating button — desktop only.

---

## 🧩 Scripts & per-game autoload

Put any `.lua` file into `scripts/` and run it with `./bin/sx <name>` (no `.lua` needed).

```bash
./bin/sober-play add "Climb Scary Worm Tower 3" AutoFarm   # always load AutoFarm with this game
./bin/sober-play list                                      # shows: NAME / PLACE ID / AUTOLOAD / TITLE
```

- **Noa** is loaded automatically for **every** game launched from a saved entry (global autoload).
- Extra scripts are stored per game (comma separated in `games.tsv`)
- Running `sx <script>` during a session records it; `sober-play save` writes it into that game's autoload list

---

## ⚙️ Performance & Settings

`sober-play` runs `bin/sober-boost` on every launch:

- closes: Firefox, Chromium/Chrome/Brave/Vivaldi/Opera/Edge, Telegram/AyuGram, Discord/Vesktop, Spotify, VLC/mpv/Celluloid, Steam, qBittorrent, OBS, Thunderbird, Zoom, Slack
- sets CPU governor to `performance` (asks for sudo password once per terminal session, or works passwordless if allowed)
- `renice -10` for `sober` / `Main`

Roblox is configured for **maximum FPS** and locked settings (`lib/applysettings.lua` + `bin/sober-settings`):

| Setting | Value |
|---|---|
| Graphics Optimization | `Performance` (manual, lowest) |
| Graphics Quality Level | `Level01` |
| FPS cap | unlimited (`FramerateCap=-1`, `DFIntTaskSchedulerTargetFps=9999`) |
| Camera | `CameraToggle` (right-click rotates camera) |
| Mouse Sensitivity | `0.25` |
| Fullscreen | `true` |
| Master Volume | `0.5` |
| Renderer | Vulkan |

---

## 🧠 How it works (short version)

- **Sober** is not an emulator: it loads Roblox's own Android x86_64 `libroblox.so` into its process and implements the missing Android layer. Sober's `sober` binary re-execs itself through `/proc/self/exe` and strips `LD_PRELOAD`, so the only preload vector that survives is **`/etc/ld.so.preload` inside the Flatpak sandbox**.
- `exec_hook.so` identifies the guest `libroblox.so` in memory by ELF build-id, loads the per-build profile from `scratch/profiles/<build-id>.ini`, and patches:
  - `luau_execute` — **transient** entry trampoline (armed only while a job is pumped, restored byte-for-byte afterwards)
  - `lua_resume` — no persistent detour (the bridge-aware resume lives in the hook's own C path)
  - `luau_load` — bytecode size limit (280 bytes) widened **only during executor loads** via a memfd alias page
- Scripts are compiled by stock Lua (`luau_compile`) then opcode-remapped to the client's wire numbering.
- Jobs run on a **child thread of the client's own Lua thread**, so globals, `Instance`, `game`, and capabilities are native.
- Capability gates are opened only for the duration of a pump/suspended job (transient patches, then restored) — the client's integrity sampling stays happy, so Vulkan keeps working on join.

More deep-dive notes live in [`docs/HOW_IT_WORKS/`](docs/HOW_IT_WORKS/).

---

## 🔄 After a Roblox Update

Roblox ships a new Android build → offsets move. Everything is resolved from signatures, so:

```bash
# launch Sober once (it downloads the new APK), then:
./install.sh
```

The installer re-extracts `libroblox.so`, re-runs `src/aob/aob_dump.py`, regenerates `profiles/<build-id>.ini` and rebuilds `exec_hook.so`. If a signature stops matching, `python3 src/aob/aob_dump.py --scan <name>` prints every hit so the pattern can be updated in `src/aob/signatures.json`.

---

## 🧯 Troubleshooting

| Problem | Fix |
|---|---|
| `SDL_CreateWindow failed: Could not get EGL display` / join crash with Vulkan | Missing Flatpak GL extension: `./bin/sbx flatpak install --user -y flathub org.freedesktop.Platform.GL.default//26.08` (NVIDIA users: install matching `org.freedesktop.Platform.GL.nvidia-*`) |
| `hook offline on 127.0.0.1:6767` | Sober wasn't started via `sober-play` / `sober-inject`, or the client is on the home screen (executor attaches to the game VM). Run `sober-play "<game>"`. |
| `PROFILE missing` in `exec_hook.log` | Roblox updated — re-run `./install.sh`. |
| `hook did not come up` | A stale Flatpak sandbox is left. `sober-play stop`, wait 2s, retry. |
| Game shows home but executor says `LuaApp` | You're not inside a game yet; `sx` retries and only runs in the experience VM. |
| No `;` menu | Run `./bin/sx Noa` after joining a game (or launch via `sober-play "<game>"`). |
| Logs | `logs/sober-inject.log`, `home/.var/app/org.vinegarhq.Sober/scratch/exec_hook.log`, `.../exec_console.log` |

---

## 🗑️ Uninstall

Everything is inside the project folder (Flatpak apps live in its private `home/`):

```bash
./bin/sober-play stop
rm -rf ~/Sober-Executor    # or wherever you cloned the repo
```

Your day-to-day Linux config (`~/.config`, `~/.local`, `/var/lib/flatpak`) was never touched.

---

## 📁 Repository Layout

```
Sober-Executor/
├── install.sh                  # one-shot installer (deps -> Sober -> Lua -> offsets -> hook -> settings)
├── bin/
│   ├── sober-play              # launcher + save/list/add/del/rm/stop/clean + auto-join + autoload
│   ├── sober-inject            # launches Sober with the hook preloaded
│   ├── sober-boost             # closes heavy apps + performance governor
│   ├── sober-settings          # locks Roblox settings XML + FFlags
│   ├── sx                      # run a Lua script / inline code in the live game
│   ├── sbx / sbx-init / …      # isolated sandbox wrapper (HOME/XDG/tmp redirected)
├── lib/
│   ├── sx.py                   # python TCP client: compile + send bytecode + read reply
│   ├── applysettings.lua       # live UserSettings enforcer (runs after every join)
│   ├── getgame.lua             # reads PlaceId + real game title via Roblox API
│   └── hook/                   # built artifacts (exec_hook.so, shim.luac, luau_compile, profiles/)
├── scripts/Noa.lua             # "Noa" cheat menu (themed Infinite Yield fork, desktop, no floating button)
├── src/
│   ├── hook/                   # exec_hook.cpp, shim.lua, luau_compile.cpp, exec_hook.map
│   └── aob/                    # aob_dump.py + signatures.json (offset resolver)
├── docs/HOW_IT_WORKS/          # deep-dive notes (process layout, Lua engine, shim, rendering, net)
└── games.tsv                   # saved games (runtime, gitignored)
```

---

## ⚠️ Notes & Credits

- This is an **offline/learning research project** for Linux game-modding and reverse engineering. Use it on accounts/places you own or are allowed to test on. Game cheats can get your Roblox account banned — that's on you.
- **Sober** © [VinegarHQ](https://sober.vinegarhq.org) — Roblox client runtime for Linux (proprietary, installed from Flathub, not bundled here).
- **Infinite Yield** © [EdgeIY](https://github.com/EdgeIY/infiniteyield) — base menu turned into **Noa** (MIT-style community script; re-themed & rebranded).
- **Lua** © [luau-lang](https://github.com/luau-lang/luau).
- Hook / shim architecture derived from public Sober reverse-engineering research (`jenshinaebal-creator/sober`), modified and fixed for stable joining (no persistent Lua patches, bridge-aware shim, transient capability gates, game-VM routing, desktop mode).

