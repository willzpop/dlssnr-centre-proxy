# dlssnr-centre proxy

A proxy `nvngx_dlssnr.dll` for Assetto Corsa + Custom Shaders Patch. It makes
CSP's DLSS 5 Neural Rendering (NR) run on the **centre screen only** of a
triple-screen setup, so NR costs about a third of what it does on all three
screens. The side screens get the plain image (no NR look). The bezels hide the
boundary.

The real NVIDIA DLL is not touched. The proxy loads it by full path from the
AC root (`<AC>\nvngx_dlssnr.dll`) and forwards everything to it.

## How it works

CSP calls `NVSDK_NGX_D3D12_EvaluateFeature` on the NR DLL. On each call the proxy
decides what to do:

| What CSP sends | What the proxy does |
|---|---|
| One NR call per screen (3 per frame) | Centre call goes to NVIDIA's DLL; each side call becomes a GPU copy Color→Output on CSP's command list (no NR) |
| One call on the whole wide image | Copies the left and right thirds Color→Output, then runs NR on the centre third only, through DLSSNR's own `*Subrect*` parameters |
| Anything it does not recognise | Passes the call through untouched |

The centre screen is found by its place in each frame's sequence of calls
(left, centre, right; frames are told apart by the time gap between them).
CSP gives both side screens the same textures, so texture identity alone cannot
separate them. CSP 0.3.2-preview2 evaluates per screen (1833x999 / 1839x999 /
1833x999 at DLSS 67 % on 7680x1440). During the first seconds of loading it
sends a few wide calls.

Measured on 2026-12-13 (RTX 5070 Ti, triple 7680x1440, DLSS 67 % model L, NR=4,
same session, switched with the hotkey):

| Mode | FPS |
|---|---|
| Centre-only NR (proxy) | ~40 (38–43) |
| Full NR | 29.8 |
| NR off | 51.2 |

## Install (AC must be closed)

1. Put `build\nvngx_dlssnr.dll` and `dlssnr_centre.ini` in `<AC root>\dlssnr-centre\`,
   or unzip the [latest release](https://github.com/willzpop/dlssnr-centre-proxy/releases/latest)
   into `<AC root>`. Don't put this DLL in the AC root itself: NVIDIA's file of the same
   name lives there.
2. In `Documents\Assetto Corsa\cfg\extension\graphics_adjustments.ini`, `[NEURAL_RENDERING]`:
   `DLSS_NR_DLL=dlssnr-centre/nvngx_dlssnr.dll`
   (`[DLSS_TWEAKS] DLSS_ALLOW_UNSIGNED=1` must stay on.)
   The "! Dec26 DLSS Triple" CSP preset in Content Manager has the same line, so
   applying that preset keeps the proxy.

**Revert:** `DLSS_NR_DLL=nvngx_dlssnr.dll`, in the live file and in the "! Dec26
DLSS Triple" CSP preset (otherwise applying the preset brings the proxy back).

## Updating the DLSS DLLs

- **DLSS Super Resolution (`nvngx_dlss.dll`):** unrelated to the proxy. Update it
  as you always have.
- **Neural Rendering (`nvngx_dlssnr.dll`):** put the new DLL in the AC root,
  replacing `<AC>\nvngx_dlssnr.dll`. The proxy loads whatever is there by path
  each time AC starts, and looks its functions up by name, so no rebuild is
  needed. To keep the new DLL somewhere else, set `RealDll=` in
  `dlssnr_centre.ini` to its full path. Leave `DLSS_NR_DLL` pointing at the
  proxy. Pointing it straight at the new DLL bypasses the proxy.
- After an update, check the first lines of `dlssnr_centre.log`: `real DLL
  loaded`, `resolved 55/55 exports` and `proxy import ... is CSP's replacement`.
  A rebuild is needed only if a new NR DLL renames its functions, or if a CSP
  update changes how it calls NR. In that second case the "CSP's replacement"
  line or the `[stats]` split would show it.

## Use

- **Ctrl+Shift+N** in game cycles: centre-only NR → full NR (proxy off) →
  NR off → centre-only. Use it for an A/B FPS comparison in one session.
- Change the shortcuts in `dlssnr_centre.ini`: `Hotkey=` (cycle), plus optional
  `HotkeyCentre=`, `HotkeyFull=`, `HotkeyOff=` that jump straight to one mode.
  Write them like `Ctrl+Shift+N`, `Alt+F9`, `F10` or `Ctrl+Num1`. The log's
  `[config]` line shows what was read; a key it can't read is logged as a
  WARNING and keeps its default. Old `HotkeyVK=` settings still work.
- After each shortcut switch a small text near the top of the centre screen says
  which mode is on ("NR: centre only", "NR: full (all screens)", "NR: off") for
  `OsdSeconds=` seconds (default 2; 0 = no text). It is a click-through window
  that never takes focus, created on the first switch and hidden otherwise
  (`src\osd.h`, shared with the EVO hook). If AC runs in exclusive fullscreen it
  may not show; borderless always does.
- `dlssnr_centre.ini` is re-read every second while AC runs.
- The log is `<AC root>\dlssnr-centre\dlssnr_centre.log` (the previous run is
  kept as `dlssnr_centre.prev.log`). Every 5 s it writes a `[stats]` line with
  fps and NR calls vs copied calls.

## The NR DLL's caller check (why the proxy jumps and routes one import)

On every export, nvngx_dlssnr.dll looks up the module its return address is in
(`GetModuleHandleExA`) and asks for that module's file name
(`GetModuleFileNameW`). It accepts the call only if the name contains
`nvngx.dll`; otherwise it fails with `NVSDK_NGX_Result_FAIL_PlatformError`
(0xBAD00002). CSP passes this by patching the `GetModuleFileNameW` import of
the NR DLL it loads: its replacement answers `nvngx.dll` for CSP's own module.

With the proxy in place that needs two things:

1. **Every export ends in a jump.** The proxy does its own work first
   (classification, side-screen copies) and then jumps to the real export. The
   real DLL therefore sees CSP's return address, not the proxy's. Side screens
   never reach the real DLL: after the copy the proxy returns Success itself.
2. **The real DLL's `GetModuleFileNameW` import goes through the proxy's
   import.** CSP patches the module *it* loaded, which is now the proxy. The
   proxy points the real DLL's import at a function that calls through its own
   import slot, so CSP's replacement answers there too. The proxy log states
   whether CSP's replacement was in place (`proxy import ... is CSP's
   replacement`). The proxy has no bypass of its own: without CSP's patch the
   check fails exactly as it would without the proxy.

## Build

Needs Visual Studio Build Tools with the C++ workload (MSVC, ml64, Windows SDK).
The build must be MSVC-ABI because NGX's parameter object is a C++ interface.

```
build.cmd
```

`tools\gen_stubs.py` regenerates `src\exports.def`, `src\stubs.asm` and
`src\export_names.inc` from the 55 exports of nvngx_dlssnr.dll 310.9.16.
