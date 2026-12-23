# Rendering, overlays, ESP, aimbot

## What executors actually use

Researched, because the answer decides where we spend time:

| Platform | Overlay |
|---|---|
| Windows executors | Dear ImGui drawn from an `IDXGISwapChain::Present` hook. `Drawing.new("Square")` is a thin Lua object model over an ImGui draw list. |
| Android mod menus | Dear ImGui with `imgui_impl_opengl3`, hooked at **`eglSwapBuffers`**; input hooked in `libinput.so`. |
| Roblox externals | Separate overlay window (DComp), memory-read from another process — "stream proof", Windows-shaped. |
| Luau-only (`imgui-roblox`, 2026) | Real ImGui compiled to Luau, three backends including **"Cesium"**: plain `Frame`/`TextLabel` instances in a `ScreenGui`. |

Two things worth keeping: ESP needs no `Drawing` at all (`Camera:WorldToViewportPoint`
does the projection; `Highlight`/`BoxHandleAdornment` are world-space), and
`Drawing.new` inside a render loop is the classic client-killer — objects belong
to the renderer, not to Luau.

## What this client is

Checked, not assumed. `libroblox.so` needs `libEGL.so` and `libGLESv2.so`, and
imports `eglSwapBuffers` once. At runtime inside the sandbox the process maps the
host `libEGL`, `libGLESv2`, `libvulkan_lvp`, `libvulkan_radeon` and
`libvulkan.so.1`, so Sober's Android EGL/GLES is a shim over host Mesa, with
Vulkan available under it.

Also already available and proven: `gethui()` (PlayerGui), `Instance.new`,
`Camera.CFrame` writes, `RunService.RenderStepped`, `Camera:WorldToViewportPoint`.

Wayland rules out the external-overlay route: no layer-shell, no global
always-on-top for a normal client over a fullscreen game. In-process only.

## Shipped: `Drawing`, tier 1

`exec/shim.lua` exposes the surface every ESP calls, drawn as Roblox UI in
`gethui()` — the Cesium approach, no graphics code in the hook.

* `Drawing.new(kind)`, `Drawing.Fonts` (`UI/System/Plex/Monospace`)
* shared: `Visible`, `ZIndex`, `Transparency` (alpha, 1 = opaque), `Color`,
  `Remove()`, `__OBJECT_EXISTS`
* `Line` (`From`/`To`/`Thickness`), `Square` (`Position`/`Size`/`Thickness`/`Filled`),
  `Circle` (`Position`/`Radius`/`Thickness`/`Filled`), `Text`
  (`Text`/`Size`/`Center`/`Outline`/`OutlineColor`/`Font`/`TextBounds`),
  `Image` (`Data`), `Triangle`/`Quad` (edge outline)
* `isrenderobj`, `getrenderproperty`, `setrenderproperty`, `cleardrawcache`

Implementation: lines are rotated Frames, filled squares/circles are Frames with
`UICorner`, unfilled squares are four edge Frames, circles use `UIStroke`, text is
a `TextLabel` with `TextStrokeTransparency` for the outline. Objects are
renderer-owned and persist until `:Remove()`.

Known limits, deliberate:

* `Triangle`/`Quad` are **outline only** — arbitrary filled polygons need real
  vertex geometry, which tier 2 gives.
* A few hundred objects is fine; thousands are not. Roblox UI is the cost.

Verified live: 8 child instances created (square + 4 edges + text + circle +
line), `isrenderobj` true, `getrenderproperty` correct, `cleardrawcache()` drops
them to 0 and flips `__OBJECT_EXISTS` false.

## Verified ESP and aimbot

One chunk, `RenderStepped` loop, one object per target created once:

```
ESP targets 11
ESP frames drawn 2844          (~3 s of frames, 11 targets)
AIM affzaar1254 dist=140.4 turn=0.702
ESP cleaned true
```

ESP = `WorldToViewportPoint` → box `Position`/`Size` from distance, name text
with distance, hidden when off-screen. Aimbot = pick the closest on-screen head,
`Camera.CFrame = CFrame.lookAt(cam.Position, head.Position)`. No input injection
involved, so nothing to fix on Wayland.

## Next: tier 2, native overlay

Step 0 was built and run: the hook exports `eglSwapBuffers` and logs frames. It
**never fired** — Sober's Android EGL resolves the host entry behind its own
shim, so the export is bypassed. The remaining route is the one Android mod menus
use anyway: inline-detour the real present function inside the guest's own mount
namespace (`dlopen("libEGL.so.1")` from the hook, or `vkQueuePresentKHR` if the
renderer picks Vulkan), exactly like the `luau_execute`/`luau_load` detours.

That is still **not a guest text edit** — it patches `libEGL`/`libvulkan`, not
`libroblox`, so the EAFNOSUPPORT kill switch stays asleep.

What tier 2 buys: one solid-colour shader plus a growing vertex buffer for
lines/quads/triangles/circles, a baked 8x10 ASCII atlas for text, same Lua
`Drawing` API backed by the bridge instead of Frames. Stream-proof, no instance
tree, per-frame cost in native code.
