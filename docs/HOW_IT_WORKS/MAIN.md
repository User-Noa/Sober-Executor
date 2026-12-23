# How `flatpak run org.vinegarhq.Sober` works

Reverse-engineered from a **live process** (not the shipped binaries) on 2026-11-27,
Sober **1.8.0**, app commit `a611b86`, Flathub `stable`, runtime `org.gnome.Platform/x86_64/51`,
Roblox Android client **2.745.1142** (`RobloxGitHash: 7180aa07a00420bbc6413c594cc8e1800dac0456`),
host Arch Linux / KDE Wayland / AMD Radeon RADV (Mesa 26.2.5).

Every claim below is tagged:

- **[OBS]** = directly observed in `/proc`, logs, or on disk during this investigation
- **[INF]** = inferred from observed structure, not directly proven
- **[UNK]** = not recoverable without ptrace/memory access (see §14)

---

## 1. One-paragraph answer

Sober is **not** an emulator, not Wine, not a VM, and not an ARM translator. It is a
**Linux process that loads Roblox's own x86-64 Android native library (`libroblox.so`) into
its own address space and implements the missing half of Android underneath it** — a
bionic-ABI `libc`/`libm`/`libdl`/`liblog`, the NDK surface (`libandroid`), `EGL`/`GLESv2`,
`OpenSLES`, `OpenMAX AL`, `mediandk`, and a native reimplementation of the Android *Java*
framework (JNI bridge) — so Roblox's Android client runs natively, at native speed, with a
Vulkan (or GLES) swapchain pointed at a Wayland/X11 window. Everything above the syscall
boundary is Roblox's real code. That is why it looks and performs like the desktop client:
because it *is* the client's native code, compiled for Android, fed a Linux surface.

Observed at sample time: **3 processes, 75 threads, ~1.34 GB RSS, 10.4k VMAs.**

---

## 2. Process tree and entrypoint chain

The desktop entry is:

```
Exec=/usr/bin/flatpak run --branch=stable --arch=x86_64 --command=sober \
     --file-forwarding org.vinegarhq.Sober -- @@u %u @@
```

`export/bin/org.vinegarhq.Sober` is just a 2-line shell script wrapping `flatpak run`.

Live tree at sample time **[OBS]**:

```
pid    ppid   rss       nlwp  comm
383772  1441  2236 KB      -   bwrap  --args 77 -- sober --
383781 383772 1464 KB      -   bwrap  --args 77 -- sober --
383782 383781 22996 KB      1  sober   /proc/self/exe --      <- supervisor, waits on 383788
383788 383782 1.34 GB       75  Main    /proc/self/exe --      <- THE GAME
383800 383788 30448 KB      1  sober   /proc/self/exe --      <- helper child
```

Key facts from that tree:

- `flatpak run` → `bwrap` (the sandbox launcher) → `/app/bin/sober`.
- **`sober` re-executes itself through `/proc/self/exe`** (`cmdline` literally reads
  `/proc/self/exe --`). The supervisor and the game are the *same binary image*, spawned as a
  child. The supervisor does nothing but `wait4()` on it (`wchan: do_waitsyscall`) **[OBS]**.
- The game process renames its `comm` to **`Main`** — that is Roblox's own main thread naming,
  i.e. this process *is* the Roblox app shell, not a wrapper around it.
- The game keeps the whole `sober` image mapped from `/memfd:sober` (anonymous file, inode
  60197, ~7.6 MB) and has no dependency on the on-disk `/app/bin/sober` path once started **[OBS]**.
- A third `sober` instance is forked *out of the game* (383800, 30 MB, 1 thread, 22 × 4 MB
  pre-reserved thread stacks). This is the UI/OS-service conduit — the log line
  `UIServicesConduit: will execute ui service binary` describes it **[OBS + INF]**.

---

## 3. The Flatpak sandbox as configured

`metadata` **[OBS]**:

```ini
[Application]
name=org.vinegarhq.Sober
runtime=org.gnome.Platform/x86_64/51
command=sober

[Context]
shared=ipc;network;
sockets=fallback-x11;pulseaudio;wayland;
devices=dri;
features=devel;
```

Flatpak manifest `finish-args` **[OBS]** (from `flathub/org.vinegarhq.Sober`):

| flag | why |
|---|---|
| `--device=dri` | `/dev/dri/renderD128` — real GPU render node, non-negotiable for Vulkan |
| `--allow=devel` | ptrace/ptrace_scope exemption **inside** the sandbox — the game needs to self-debug/inject; manifest comment: "ptrace access inside the sandbox should be no big deal" |
| `--share=ipc` | shm / X11 perf / dmabuf |
| `--share=network` | game + VinegarHQ update service |
| `--socket=wayland`, `--socket=fallback-x11` | surface; Wayland preferred |
| `--socket=pulseaudio` | audio + mic (voice chat) |

Runtime facts **[OBS]**: `NoNewPrivs: 1`, `Seccomp: 2` (filtered, 1 filter),
uid/gid 1000, caps all zero, `XDG_*` redirected to `~/.var/app/org.vinegarhq.Sober`.

Mounted inside the sandbox (from `/proc/383788/mountinfo`): `/app`, `/usr`, the GL runtime
(`/usr/lib/x86_64-linux-gnu/GL/default`), `codecs-extra`, host theme, `/run/host/fonts`,
per-app `/usr/lib/x86_64-linux-gnu/*` ld.so.conf entries, `/proc`, `/sys/{class,bus,dev}`,
`/dev/dri`, Wayland socket. No `/bin`, no `/tmp` sharing with host, no home except the
per-app dir.

There is **no `--filesystem=home`** and no `--device=all`. Input devices reach the game through
SDL3/libinput on the Wayland/X11 seat, and gamepads through explicit hidraw permission
(`allow_gamepad_permission`) rather than a blanket device grant **[OBS config + INF]**.

---

## 4. What it downloads and where it puts it

First launch logs **[OBS]** (from `data/sober/sober_logs/2026-11-11_19-30-30.log`):

```
info: state:   wants_bundle_install: yes
info: state:   do_package_install: yes
info: state: downloading Roblox from update service...
info: download: will download resource to file .../packages/x86_64/com.roblox.client/base.apk
info: download: downloaded resource to file  ... base.apk
info: download: will download resource to file .../split_config.x86_64.apk
info: state: installed Roblox using update service
```

- The APK is **not** redistributed in the Flatpak. Sober fetches it at runtime from
  `https://sober.vinegarhq.org/...` ("update service"). The Flathub build only ships
  `sober`, `sober_services`, `libloader.so`, `libbadcpu.so` (~18 MB installed) **[OBS]**.
- If that service (or DNS) is unreachable, launch is **fatal**: `Failed to fetch remote
  manifest required for operation.` — Sober cannot start offline on a cold cache **[OBS]**.
- A **remote app manifest** fetched on every boot controls `app_settings` / flags, e.g.
  `{"app_settings":{"FFlagUIGpuGradient12":false,"FIntAutomaticDRSHundredthPercent":0},"r1":1,"u":1}` **[OBS]**.

### Package contents (verified by unzipping, not assumed)

`base.apk` — 104.5 MB, 2370 entries: `AndroidManifest.xml`, **3 × `classes.dex`**,
599 `assets/` (incl. `assets/ExtraContent/LuaPackages/...`, fonts, sprites), 1526 `res/`.
→ the Java/Kotlin app + all Lua LOD assets live here.

`split_config.x86_64.apk` — 53.7 MB: the native side.

| member | size |
|---|---|
| `lib/x86_64/libroblox.so` | **116,461,944 B** — the whole engine |
| `lib/x86_64/libbacktrace-native.so` | 5.9 MB |
| `lib/x86_64/libzstd-jni-1.5.7-6.so` | 726 KB |
| `lib/x86_64/librenderscript-toolkit.so` | 385 KB |
| `lib/x86_64/libimage_processing_util_jni.so` | 49 KB |
| `lib/x86_64/libdatastore_shared_counter.so` | 6 KB |
| `lib/x86_64/libtrampoline.so` | 4.9 KB |
| `lib/x86_64/libsurface_util_jni.so` | 4.9 KB |

`libroblox.so` header **[OBS]**: `ELF 64-bit LSB shared object, x86-64, for Android 26,
built by NDK r28c, SONAME [libroblox.so], stripped`.

**This is the load-bearing fact of the entire design**: Roblox ships a real **x86-64**
Android build. No instruction translation, no JIT, no ARM64 emulation is required on an
AMD64 host. Sober's job is ABI + framework compatibility, not CPU emulation.

---

## 5. Where the files live at runtime

```
~/.var/app/org.vinegarhq.Sober/
├── config/sober/config.json          # user settings (hand-editable, JSON)
├── data/sober/
│   ├── packages/x86_64/com.roblox.client/{base,split_config.x86_64}.apk
│   ├── assets/{content,ExtraContent,android,asset_overlay,
│   │           ota_rbxm_decompressed_cache/, UniversalApp_cache, ixp_cache_random_id}
│   ├── appData/                      # Roblox's own "app data dir"
│   │   ├── ClientSettings/IxpSettings.json
│   │   ├── GlobalBasicSettings_13.xml, frm.cfg, AnalysticsSettings.xml
│   │   ├── rbx-storage.db (+ -wal), rbx-storage/, rbx-storage-sc/
│   │   ├── LocalStorage/, OTAPatchBackups/, logs/
│   ├── cookies                       # 989 B session cookie jar
│   ├── state                         # JSON: app_version, roblox_uid, onboarding flags
│   ├── sober_logs/YYYY-MM-DD_HH-MM-SS.log + latest.log symlink
│   └── exe/ (empty until a manual binary install)
├── cache/sober/{http,rbx-storage/<2-hex>/…,shadercachevk.bin,wob/,raknet/,
│                sounds,videos,ContentProvider_3,…}
└── .ld.so/<sha256> + active symlink    # pre-built glibc ld.so.cache
```

- `state` **[OBS]** carries `app_version: "2.745.1142"`, `roblox_uid`, `r1_enabled`,
  `has_seen_onboarding`, `graphics_oom_workaround_stage`.
- `.ld.so/<hash>` is a **`glibc-ld.so.cache1.1` binary** (652 libs) — Sober caches the
  sandbox's ldconfig output to avoid rescanning `/usr/lib` on every dlopen **[OBS]**.
- `cookies` is the shared login: `sober_services` writes it, the game reads it.

---

## 6. The core: a bionic ABI shim, in-process

`readelf -d libroblox.so` **[OBS]**:

```
NEEDED  libandroid.so   liblog.so   libOpenMAXAL.so   libmediandk.so
NEEDED  libGLESv2.so    libEGL.so   libOpenSLES.so
NEEDED  libdl.so        libm.so     libc.so
SONAME  libroblox.so
```

**None of those files exist anywhere on disk or in `maps`.** In the live process, the only
Android-side image is:

```
7fc18a61e000-7fc190f67000 r-xp  105.3 MB  00:01 58253  /memfd: (deleted)   <- libroblox.so code
7fc190f6a000-7fc191462000 r--p   68.6 MB  00:01 58253  /memfd: (deleted)   <- rodata
7fc191465000-7fc191537000 rw-p    7.0 MB  00:01 58253  /memfd: (deleted)   <- data/bss
```

So `libroblox.so` is loaded from an **anonymous in-memory file** (its split-APK zip entry
streamed into a `memfd` at startup) and its imports are resolved against code that already
lives in the `sober` process. The Android "libraries" are therefore **shims inside the
runtime**, not files.

### The exact API surface it has to provide

Parsed `libroblox.so`'s `.dynsym` directly (1183 symbols, **587 undefined**, 554 PLT entries).
The undefined set is the compatibility contract. Highlights:

| class | symbols (observed) |
|---|---|
| bionic libc internals | `__sF` (bionic's `FILE` array), `__errno`, `__FD_SET_chk`/`__FD_CLR_chk`/`__FD_ISSET_chk`, `__memcpy_chk`/`__strcpy_chk`/`__vsnprintf_chk`…, `__cxa_atexit`, `__register_atfork`, `__stack_chk_fail`, `__system_property_get`, `__ctype_get_mb_cur_max`, `mallinfo`, `gettid`, `android_set_abort_message`, `__assert` |
| NDK / libandroid (59) | `ANativeWindow_{acquire,release,fromSurface,getWidth,getHeight}`, `AAssetManager_{fromJava,open}`, `AAsset_{getBuffer,getLength,openFileDescriptor,close}`, `AConfiguration_*`, `ALooper_{prepare,acquire,release,addFd,removeFd,pollOnce,forThread}`, `AHardwareBuffer_{acquire,release}`, `AImageReader_*`, `AImage_*`, `AMediaCodec_*`, `AMediaFormat_*` |
| EGL / GLES2 (91) | `eglCreateWindowSurface`, `eglSwapBuffers`, `eglGetDisplay`, `eglSwapInterval`, `glCompressedTexImage2D`, `glDrawElements`, … |
| OpenSL ES / OpenMAX AL / mediandk | `sl[A-Z]*` symbols via `libOpenSLES.so`; codec/extractor/format API via `libmediandk.so`; `libOpenMAXAL.so` |
| logging | `__android_log_print`, `__android_log_write`, `__android_log_buf_write`, `__android_log_assert` |
| host-plumbing | `fork`, `execv/execve`, `ptrace`, `dlopen/dlsym/dl_iterate_phdr`, `syscall`, `prctl`, `madvise`, `memfd`-adjacent calls |
| loader marker | `__start_ls_rbx_dyninit1` / `__stop_ls_rbx_dyninit1` — a custom init-array section the shim's loader walks to run constructors |

That marker plus `dl_iterate_phdr` is the signature of **hand-rolled ELF loading** — glibc's
`ld.so` never sees this library.

### What that means

- **No JVM, no ART, no Dalvik.** Only `classes.dex` exists on disk; there is no `libart.so`,
  no `libdvm`, no dex2oat, no JIT arena (`rwx` mappings in the game: **0**) **[OBS]**.
  The Java layer's *behaviour* is reimplemented natively by Sober and exposed to `libroblox.so`
  as JNI: live log tags `JNIMain`, `rbx.JNIRobloxSettings`, `rbx.jni`, `JNIAppBridge`,
  `nativeAppBridgeV2UpdateSurfaceAppWithPlatformParams`, `android_set_abort_message` **[OBS]**.
- The `android.*` / `com.roblox.client.*` Kotlin code that Roblox's native code calls into is
  provided by this shim; the game does not know it is not on Android.
- **Nothing is emulated at the CPU level.** `libbadcpu.so` exists for one narrow job (next §).

---

## 7. The loader: `libloader.so`

`libloader.so` (4 MB, Rust) is the ELF loader + Android environment setup **[OBS + INF]**:

- Rust `goblin` crate strings present (`goblin::elf::dynamic`, "Failed to parse section
  headers", "Malformed section header", GNU hash parsing).
- Imports confirm loader/spawn duties: `mmap64`, `mprotect`, `munmap`, `__tls_get_addr`,
  `dl_iterate_phdr`, `dladdr`, `dlopen`, `fork`, `execvp`, `posix_spawnp`,
  `chroot`, `setuid`, `setgid`, `setgroups`, `setpgid`, `setsid`, `pidfd_spawnp`,
  `epoll_*`, `eventfd`, `pipe2`, `sigaction`, `pthread_*`, `getauxval`.
- It is a `DT_NEEDED` of `sober` and itself `DT_NEEDED`s `libbadcpu.so` → both are in the
  game's address space from the first instruction:

```
/app/bin/libbadcpu.so   0x7fc2ac042000 … (r--/r-x/rw-)
/app/bin/libloader.so   0x7fc2ad000000 … (r--/r-x/rw-, 2.2 MB rw- data)
```

Sequence, as reconstructed from symbols + log timing **[INF, strongly supported]**:

1. Read `split_config.x86_64.apk`, stream `libroblox.so` into a `memfd`, `mmap` it.
2. Relocate it (DT_RELA + 554 PLT slots) against the shim's symbol table.
3. Set up TLS (`__tls_get_addr` is imported by the loader for exactly this reason).
4. Walk `__start_ls_rbx_dyninit1`…`__stop_ls_rbx_dyninit1` and run constructors.
5. `fork`/`posix_spawn` the game child (uid/gid/pgroup/session set, chroot path exists but
   is not used inside Flatpak), pass the control channel, hand over execution.
6. Stay resident as epoll/eventfd supervisor; forward surfaces and app-interface events.

Note: `sober` itself imports `ptrace` — consistent with the process being deliberately
`PR_SET_DUMPABLE`-hostile and self-inspecting, which is exactly why its rodata and
`/proc/pid/mem` are unreadable to outsiders (§14) **[OBS + INF]**.

### `libbadcpu.so` — the only "emulation" in the stack

390 KB Rust library. Behaviour **[OBS + INF from imports/strings/plan]**:

- Installs a `SIGILL` handler. The game's `SigCgt` includes **SIGILL** (`0x…400a` = SIGINT,
  SIGILL, SIGTERM, + RT) — the handler is live in the game process, not the supervisor **[OBS]**.
- On a trapped instruction it decodes it, emulates the result, and advances `RIP`.
- It is a *feature-gap* patcher (POPCNT/MOVBE/LZCNT/TZCNT/ANDN/BLSI/BLSMSK/BLSR class),
  not a CPU emulator. Hard floor: SSE4.1/SSE4.2 (matches the VinegarHQ requirement to
  `grep sse4_1 /proc/cpuinfo`).
- Its presence explains why Sober refuses to run on pre-2008 x86-64 and why ARM64 support was
  dropped: on ARM there is no Roblox x86 code to signal-trap into.

---

## 8. Graphics

Observed in the live process and log **[OBS]**:

```
/dev/dri/renderD128                              (Mesa RADV, render node)
/usr/lib/x86_64-linux-gnu/GL/default/lib/libvulkan.so.1.4.357
                              .../libvulkan_radeon.so  (+ libLLVM.so.22.1, libdrm_amdgpu)
                              .../libvulkan_lvp.so     (+ libLLVM)  <- loaded then rejected
                              .../libVkLayer_MESA_device_select.so
```

Log sequence:

```
window: Will load Vulkan libs
window: Will create window; create_hidpi=false, create_vulkan=true, create_opengl=false
[FLog::Graphics] Vulkan: Using extension: VK_KHR_surface
[FLog::Graphics] Vulkan: Using extension: VK_KHR_get_physical_device_properties2
[FLog::Graphics] Vulkan: Using extension: VK_KHR_android_surface     <-- the trick
[FLog::Graphics] Vulkan: Device llvmpipe … is emulated, skipping       (lavapipe filtered)
[FLog::Graphics] VULKAN heapIndex = 0/1 … unifiedMemory = false
[FLog::Graphics] Vulkan Device: AMD Radeon Graphics (RADV RENOIR)
[FLog::Graphics] Vulkan: swapchain images 4 present mode 0 format 44 size 1366x694
vulkan: create swapchain with w 1366 h 694
```

How it works **[OBS + INF]**:

1. Sober creates the real window itself (Vulkan libs loaded via `volk`, aka a private loader,
   before any Roblox code runs — `window:` log lines come from Sober, not Roblox).
2. It publishes an instance/device whose extension list includes **`VK_KHR_android_surface`**,
   a Vulkan extension that does not exist on Linux. Sober synthesises it so Roblox's Android
   renderer — which only knows `vkCreateAndroidSurfaceKHR` — gets a real swapchain on a
   Wayland surface.
3. `ANativeWindow_fromSurface` (imported by `libroblox.so`) returns Sober's surrogate window
   object; `ANativeWindow_getWidth/getHeight` feed it the real window size.
4. Buffers are shared as dmabuf: `memfd:lp_dma_buf`, `memfd:kwin-dmabuf-feedback-table`,
   `wl_cursor_surfa` thread — native Wayland presentation, no XWayland copy **[OBS]**.
5. Shader/pipeline caches are Sober-managed on disk: `cache/sober/shadercachevk.bin`
   (414 KB here) plus Mesa's `mesa_shader_cache/`, `radv_builtin_shaders/` **[OBS]**.
6. Fallback: `config.json → use_opengl: true` switches to `libEGL`/`libGLESv2`
   (`libGLdispatch`, `libGLESv2` are mapped) — the shim's EGL layer on Mesa.
7. Android texture formats: log `vulkan: using emulated fast ETC2 support` — Sober advertises
   ETC2 support and decompresses/handles it host-side (hence `detex`).

Device spoofing: `device_params_impls$json` reports a synthetic Android device profile
(`device_memory_mib`, `is_low_ram_device`) computed from the host, and `graphics_optimization_mode`
(`quality|balanced|performance`) steers the OTA client-settings patch that Roblox downloads.

---

## 9. Audio and media

- `--socket=pulseaudio`; the shim exposes `OpenSLES` + `AAudio`/`libOpenSLES.so`; log shows
  `[FLog::Audio] InputDevice 0: Android audio output(...) 48000/2/4` and threads
  `PulseMainloop`, `PulseHotplug`, `SDLAudioP15` **[OBS]**.
- Media: `AMediaCodec_*`, `AMediaFormat_*`, `AMediaExtractor`, `AImageReader_*`,
  `AHardwareBuffer_*` are all imported by `libroblox.so` and implemented by the shim; the
  game's `VideoThreadPool` threads and `cache/sober/videos/` show the pipeline in use
  (screen recording / Moments / video capture), plus `VideoScreenCaptureService` self-test
  JSON in the log **[OBS]**.
- Voice chat rides the same Pulse connection (the manifest notes mic access).

## 10. Input

- Sober links **SDL3** (its own build: SDL3 backend JSON blobs for wayland/x11/vulkan are
  embedded) and `libusb_event` / `--usb-list` extra args **[OBS]**.
- Android input is reconstructed for the guest: `ALooper_addFd`, `AInputQueue`,
  `AKeyEvent`/`AMotionEvent` equivalents, plus `glViewTextBoxFocused()/FocusLost()` JNI
  callbacks that the shim raises so Roblox opens/closes the soft-keyboard path (logged by
  `rbx.input`) **[OBS]**.
- `touch_mode: off|on|fake-off`, `allow_gamepad_permission`, `enable_mobile_home_screen`,
  `use_console_experience` are Sober-side switches that change *what device class* Roblox
  thinks it is running on — implemented by lying to the shim's configuration/device reports,
  not by modifying Roblox **[OBS config + INF]**.

## 11. Networking, assets, cache

- Guest HTTP goes through its own stack over the shim's `socket/connect/sendmsg/recvmsg/
  getaddrinfo` (bionic API names), and Roblox's CURL-based client logs `CURLOPT_ERRORBUFFER`,
  `RakNet`, `HttpClient`, `BatchAssetApi`, `RBX IoEvLoop`, `RBX IO` threads **[OBS]**.
- Live session evidence of the game's own transport: `[FLog::Network] binding socket on
  inaddr_any:0`, `WebSocketTraceError ws: 0 url: http://10.110.101.222:5052` (a LAN game
  server), `[FLog::SessionL2ValidationHelper] onSessionHeartbeat` every 20 s **[OBS]**.
- Asset pipeline: `rbx-storage.db` (SQLite, ~9.7 MB) + `rbx-storage/<2-hex>/` content-addressed
  blobs (258 dirs) + `cache/sober/http`, `http-wob`, `wob/`, `ContentProvider_3/`,
  `TemporaryCageMeshProvider/` **[OBS]**.
- The APK itself is a live asset source: the game maps `base.apk` read-only and pulls
  entries through `AAssetManager_*` — observed `mmap` of
  `.../com.roblox.client/base.apk` at file offset `0x0637e000`, `r--s` **[OBS]**.
- OTA: `DataModelPatchConfigurer` downloads `UniversalApp.rbxm` / `InExperience.rbxm` patches,
  caches them in `assets/ota_rbxm_decompressed_cache/<assetId>/`, polls every 3600 s **[OBS]**.

## 12. Login, cookies, and the UI split

Three layers, clearly separated in the live data:

| layer | who provides it | evidence |
|---|---|---|
| Roblox login page (web) | **`sober_services`** — GTK4 + libadwaita + **WebKitGTK 6** (`libwebkitgtk-6.0`, `libjavascriptcoregtk-6.0`, `libsoup-3`), message handler `RobloxWKHybrid`, command `executeRoblox`, `AdwNavigationView` onboarding + settings | binary deps + `sober_services` runs on first launch only |
| Session cookie | plaintext `data/sober/cookies` (989 B), or libsecret if `use_libsecret: true` | file on disk |
| In-game UI (home, avatar, games) | **Roblox itself** — Lua `UniversalApp.rbxm` / `rbxasset://places/Mobile.rbxl`, i.e. the Android client's own UI | log `Loading rbxasset://places/Mobile.rbxl`, `setAssetFolder .../assets/content/` |

So "Sober's UI" is really only the *login/settings* window; everything else you interact with
is Roblox's Android UI running natively, optionally forced into desktop layout
(`enable_mobile_home_screen: false` by default).

## 13. Lifecycle — what actually happens from exec to gameplay

From the live log of the running session **[OBS]**, with deltas in ms:

```
logging_started 181          # log file + app tag s0128-20136-x86_64-gnu
init_app_info 0.03           # CPU model, OS release, desktop (KDE/Wayland)
runtime_handler 119          # runtime selection/prep
update_flags_from_remote_manifest 0.03
state: using manifest object {...,"r1":1,"u":1}
fs_init 55                   # resolve ~/.var paths
check_security 155           # integrity / tamper checks
core_runtime 0.07 → app_core 97
devices_init 303             # GPU/audio/input enumeration
global_window_init 0.01
window: Will load Vulkan libs → create window (vulkan=true, opengl=false)
gamemode_init 95             # libgamemode.so mapped, GameMode requested
interface_init 2.8
JNIMain: TelemetryProtocol::setProcessTimeOverride
device_params_impls$json {...,"is_low_ram_device":false}
Roblox: [FLog::AndroidGLView] nativeInitClientSettings
Roblox: [FLog::ClientRunInfo] RobloxChannel = production
state: Applying remote app settings override: FFlagUIGpuGradient12=false
lifecycle: interface_start 203          # <- guest shim brings the app shell up
Roblox: Vulkan android-surface path, swapchain created
lifecycle: pre_main_loop 145 → enter_main_loop
app_interface$json {"place_id":"0","type":"game_loaded"}
app_interface$json {"type":"will_handle_app_startup"} → {"did_handle_app_startup"}
app_interface$json {"type":"will_handle_start_game"}  → {"did_handle_start_game"}
app_interface$json {"place_id":"18667984660","type":"game_loaded"}
```

`app_interface$json` is Sober's own **event bus** between the game process and the conduits
(UI, URI handling, window manager) — newline-delimited JSON, one event per line, exactly the
"interface" a desktop client shell would expose to an OS **[OBS]**.

Roblox-side stage machine visible in the log: `Native` → `UGCGame`, with
`nativeAppBridgeV2UpdateSurfaceAppWithPlatformParams` /
`...UpdateSurfaceGameWithPlatformParams` calls each time the surface changes **[OBS]**.

---

## 14. Thread model (live, 75 threads in `Main`)

| thread name | count | meaning |
|---|---|---|
| `Main` | 16 | Roblox app shell / JNI main, per-surface, data-model |
| `RBX Worker A…L` | 12 | engine job system (FIFO workers) |
| `exe:disk$0…3` | 4 | Lua TaskScheduler "exe:disk" pools |
| `sober` | ~7 | Rust runtime threads (loader/IO/conduit) |
| `RBX IoEvLoop 0`, `RBX IO` | 3 | transport event loops |
| `HttpClient`, `HttpThreadPool`, `BatchAssetApi` | 5 | asset/HTTP |
| `DynamicFastVar` | 1 | FFlag fast-variable manager (RCU-ish) |
| `FlaggedThread` | 1 | deferred flag cache writer |
| `wl_cursor_surfa`, `PulseMainloop`, `PulseHotplug`, `libusb_event`, `SDLTimer`, `SDLAudioP15` | 6 | Sober's SDL3/Wayland/Pulse/libusb host threads |
| `VideoThreadPool` | 2 | capture/encode |

CPU distribution at sample time (jiffies, user+sys): `Main` 4801, `RBX Worker C` 4524,
`RBX Worker A` 1696, `RBX Worker B` 1621 — i.e. render + job system dominate, as expected
from a real engine **[OBS]**.

Memory at sample time **[OBS]**:
`Rss 1.34 GB` (`Pss_Anon 1.15 GB`, `Pss_File 50 MB`, `Private_Dirty 1.25 GB`), `[heap]` 81 MB,
two **1 GB `[anon:mimalloc]` reservations** (mimalloc arenas — Roblox's own allocator,
`mi_option_arena_reserve=1048576` in the log), 10,413 VMAs.

---

## 15. Reading it live — the commands that produced this

```bash
# tree + identity
ps -eo pid,ppid,rss,nlwp,comm,args --forest | grep -A3 bwrap

# what the game process really has mapped
awk '{print $6}' /proc/<pid>/maps | grep -v '^$' | sort -u
grep -E 'memfd|apk|\.so' /proc/<pid>/maps

# component sizes per region class
awk '{split($1,a,"-"); sz=strtonum("0x"a[2])-strtonum("0x"a[1]); print sz, $6}' /proc/<pid>/maps \
  | sort -rn | head

# thread names
for t in /proc/<pid>/task/*; do cat $t/comm; done | sort | uniq -c | sort -rn

# live behaviour
tail -f ~/.var/app/org.vinegarhq.Sober/data/sober/sober_logs/latest.log
cat /proc/<pid>/smaps_rollup
cat /proc/<pid>/status          # Seccomp, NoNewPrivs, SigCgt (SIGILL handler present)
cat /proc/<pid>/mountinfo       # what the sandbox exposes

# ELF facts without section headers
readelf -d libroblox.so | grep NEEDED
# .dynsym via PT_DYNAMIC/DT_GNU_HASH (section headers are stripped from Sober's own bins)
```

**What is *not* reachable from outside** **[OBS]**:

```
/proc/<pid>/mem      -> EACCES
/proc/<pid>/fd       -> EACCES
/proc/<pid>/environ  -> EACCES
/proc/<pid>/io       -> EACCES
/proc/<pid>/syscall  -> EACCES
```

Reason (**corrected after a direct test, see `Local_lua_engine.md` §5**): ancestry is *not* the
blocker. Even as the direct parent of the game process, `PTRACE_ATTACH` returns `EPERM` and
`/proc/<pid>/{mem,environ,fd}` are denied, because the game is **`dumpable=0`** — its
`/proc/<pid>/fd` is owned by `root:root`, which is the kernel's signature for that state. Only a
process holding `CAP_SYS_PTRACE` in the initial user namespace can attach to a non-dumpable
process, and the Flatpak sandbox has every capability set empty. Its `.rodata` is also
obfuscated/encrypted on disk — `strings` yields almost nothing (`vulkan`: 3 hits in 7.6 MB),
which is why every string in this document came from **logs, `/proc`, the APK, or config**,
never from disassembling Sober.

So a descendant relationship is necessary but **not sufficient**:

```bash
flatpak run --command=sh org.vinegarhq.Sober   # inside sandbox, --allow=devel
  ./sober &                                    # our child -- still EPERM on attach
```

Memory-level access (shim symbol table, real relocation targets, decrypted rodata) needs one of:
root / `CAP_SYS_PTRACE`, or a supported in-process injection point. Both `LD_PRELOAD` and APK
patching were tested and are closed — `Local_lua_engine.md` §5 has the receipts.

---

## 16. Correcting the popular claims

Third-party write-ups (e.g. the `sober-oss` notes) claim Sober "translates the Android ARM64
binary to x86-64 using a Dalvik/ART-like layer" and that `libloader.so` performs
`chroot`/`setuid` sandboxing of a forked Roblox binary. What the live process shows:

| claim | reality |
|---|---|
| "ARM64 → x86-64 binary translation" | No. `libroblox.so` is an **x86-64** Android build (NDK r28c). Nothing translates instructions. |
| "Dalvik/ART layer translating dex" | No ART/Dalvik is loaded; no `rwx`/JIT mappings exist. `classes.dex` ships in the APK but is **not** executed — the Java layer is natively reimplemented as JNI stubs. |
| "forks a child and chroots it" | It forks/execs **itself** (`/proc/self/exe`), and inside Flatpak the chroot path is moot — bwrap already sandboxes. `libloader` does import `chroot/setuid`, so the standalone path exists, but the running configuration is Flatpak's. |
| "emulates missing CPU features (AVX)" | Only feature-gap instructions, via `SIGILL` (SSE4.1 floor). The `SIGILL` handler is confirmed present in the game's signal mask. |
| "open source reimplementation is possible" | The hard part is the bionic libc/NDK shim + `VK_KHR_android_surface` + native Android framework, all of which are obfuscated, non-dumpable, and closed. |

---

## 17. Summary diagram

```
flatpak run org.vinegarhq.Sober
        │
        ├─ bwrap  ── seccomp, NoNewPrivs, /app, /usr, /dev/dri, wayland, pulse, network
        │
        └─ /app/bin/sober  (supervisor, Rust, waits)
                 │ fork/exec /proc/self/exe
                 ▼
        ┌─────────────────────────── Main (the game) ───────────────────────────┐
        │                                                                      │
        │  memfd:sober  ── Rust runtime: window (SDL3+volk+Vulkan),            │
        │                  Vulkan instance exposing fake VK_KHR_android_surface │
        │                  Pulse, libusb, GameMode, cookies, app_interface bus  │
        │                                                                      │
        │  libloader.so ── goblin ELF loader: memfd(libroblox.so) → mmap →     │
        │                  relocate → TLS → run __ls_rbx_dyninit1 ctors        │
        │  libbadcpu.so ── SIGILL handler (CPU feature-gap patcher)            │
        │                                                                      │
        │  bionic/NDK shim (in-process, not a file):                           │
        │    libc/libm/libdl/liblog  __sF __errno __*_chk mallinfo gettid      │
        │    libandroid             ANativeWindow/AAsset/ALooper/AImageReader  │
        │    EGL + GLESv2           eglCreateWindowSurface → Wayland dmabuf    │
        │    OpenSLES/OpenMAXAL/mediandk   audio + video                       │
        │    Java framework         JNI: JNIMain, JNIAppBridge, rbx.jni        │
        │                                                                      │
        │  ┌──────────────── libroblox.so (116 MB, Android 26, x86-64) ─────┐  │
        │  │ Roblox engine: RBX Worker*, IoEvLoop, HttpClient, mimalloc,    │  │
        │  │ Luau, DataModelPatch/OTA, RakNet, UniversalApp.rbxm UI         │  │
        │  └───────────────────────────────────────────────────────────────┘  │
        └──────────────────────────────────────────────────────────────────────┘

  sober_services (GTK4 + WebKitGTK) ── login page → data/sober/cookies
  sober → sober.vinegarhq.org ──────── APK download + remote app manifest/flags
```

**Bottom line:** Sober is an **Android-native compatibility runtime**, not an emulator. The
client you play is Roblox's real x86-64 Android binary, running natively; what VinegarHQ built
is everything Android would have given it — libc, NDK, graphics, audio, Java framework — plus a
private ELF loader, a feature-gap signal patcher, and a Vulkan surface bridge.
