<p align="center">
  <picture>
    <source media="(prefers-color-scheme: dark)" srcset="docs/images/weft-logo-dark.gif">
    <img src="docs/images/weft-logo-light.gif" width="380" alt="Weft">
  </picture>
</p>

<h3 align="center">Write Web. Run in-engine.</h3>

<p align="center">
  <strong>C++20</strong> · <strong>Pure C ABI</strong> · <strong>D3D11 / D3D12 / Vulkan / Metal</strong> · <strong>Windows / macOS / iOS / Android</strong>
</p>

<p align="center">
  <strong>English</strong> · <a href="README.zh-CN.md">简体中文</a>
</p>

<p align="center">
  <sub>The animated logo above is rendered by Weft itself using pure SVG strokes and CSS keyframes (<a href="examples/logo">examples/logo</a>).</sub>
</p>

---

**Weft** is an embedded Web UI runtime engineered for real-time game engines. Build game interfaces with HTML, CSS, and JavaScript—no separate browser process, no pixel readback, and no hijacking your main loop. Every draw call is recorded directly into your engine's own GPU command lists through a pure C ABI.

<p align="center">
  <img src="docs/images/showcase/dark-fantasy-rpg.png" width="99%" alt="CRPG UI">
</p>
<p align="center">
  <img src="docs/images/showcase/pop-jrpg-battle.png" width="49%" alt="JRPG 3D In-Game UI">
  <img src="docs/images/showcase/4x-strategy.png" width="49%" alt="4X Strategy UI">
</p>
<p align="center">
  <img src="docs/images/showcase/tactical-fps.png" width="49%" alt="Tactical FPS HUD">
  <img src="docs/images/showcase/cozy-workshop.png" width="49%" alt="Cozy Workshop UI">
</p>

## Key Features

### Draw directly into your GPU pipeline.

Record native D3D11, D3D12, Vulkan, and Metal command lists into Unreal Engine RDG/RHI, Unity, Godot, or a custom renderer. Frosted-glass backdrop blur, vector clipping, gradient masks, blend modes, and radial cooldown sweeps—all zero-copy.

<p align="center">
  <img src="docs/images/showcase/feature-effects.png" width="100%" alt="GPU CSS Effects">
</p>

### Unmodified web libraries, ready out of the box.

Powered by embedded QuickJS-ng—run upstream React, D3, Zustand, and KaTeX without patching a single line of source. Save your UI files and hot-reload live without recompiling your game.

<p align="center">
  <img src="docs/images/showcase/feature-katex.png" width="100%" alt="KaTeX & SVG">
</p>

### Ruby annotations, aligned to the glyph.

Native CSS Ruby support. Per-character furigana for Japanese dialogue and phonetic pinyin for rare CJK characters—aligned cleanly with a single `<ruby>` tag.

<p align="center">
  <img src="docs/images/showcase/feature-ruby.png" width="100%" alt="CSS Ruby">
</p>

### Left-to-right or right-to-left, equally native.

Built-in HarfBuzz, FreeType, and SheenBidi deliver native Arabic and Hebrew bidirectional shaping, RTL layout mirroring, and complex-script ligatures for Thai and Devanagari.

<p align="center">
  <img src="docs/images/showcase/feature-bidi.png" width="100%" alt="Arabic BiDi & Complex Scripts">
</p>

---

- **Sub-millisecond updates for 1,000-node HUDs.** Style cascade, Yoga layout, glyph shaping, and display lists run incrementally—recomputing only the narrow slice that actually changed.
- **Zero-copy 3D & UI interoperability.** Drive 3D world anchors (`data-anchor`) directly on the render thread, bypassing script and reflow; share GPU textures both ways—3D stages inside UI, and UI rendered onto 3D surfaces.
- **Native input across desktop, mobile, and gamepad.** Mouse and keyboard, multi-touch with inertial scrolling, OS IME (IMM / TSF / CoreText), gamepad spatial navigation, and mobile safe areas (`env(safe-area-inset-*)`).
- **Inspect with Chrome in dev, ship clean in release.** Attach Chrome DevTools for live DOM inspection and hot reload during development, with core behavior verified frame-for-frame against Chrome; in Release builds, debugging code and networking symbols are stripped completely at compile time.

## Platforms & Graphics Backends

| Platform | Graphics Backends | Integration & Status |
| --- | --- | --- |
| **Windows x64** | D3D11 · D3D12 · Vulkan | Full support (static library / DLL), verified in production UE5 and Unity projects |
| **macOS arm64** | Metal | Full support (static library / `.dylib`), including native 2D HUD and 3D in-game UI samples |
| **iOS arm64** | Metal | Full support (static library), including touch input, safe areas, and CoreText system fonts |
| **Android arm64** | Vulkan | NDK (`arm64-v8a`) cross-compilation and system font discovery |
| **Custom Engines** | Built-in / Custom Backend | Pure C ABI under [`include/weft`](include/weft); see [`samples/engine-host`](samples/engine-host) |

## Architecture

Weft strictly separates **logic updates** from **GPU command recording**—it never hijacks your host main loop and never spawns hidden render threads:

```text
┌────────────────────────── Host Logic / UI Thread ──────────────────────────┐
│   weft_view_set_model / emit / pointer / key / touch / gamepad / anchors   │
│                                     │                                      │
│                                     ▼                                      │
│  QuickJS-ng & DOM ─▶ Incremental Style ─▶ Yoga Layout ─▶ HarfBuzz / BiDi   │
│                                     │                                      │
│                                     ▼                                      │
│                 Immutable Frame Snapshot (weft_view_frame)                 │
└─────────────────────────────────────┼──────────────────────────────────────┘
                                      │  Thread-safe ownership handoff
┌─────────────────────────────────────▼──────────────────────────────────────┐
│                          Host Render / RHI Thread                          │
│  weft_renderer_prepare_scene ─▶ weft_renderer_encode (host command list)   │
│                                     │                                      │
│              D3D11 / D3D12 / Vulkan / Metal / Custom Backend               │
│                                     │                                      │
│    GPU fence signals weft_renderer_notify_completed to retire resources    │
└────────────────────────────────────────────────────────────────────────────┘
```

For full threading contracts, incremental invalidation, and GPU resource lifetimes, see [System Architecture & Rendering Pipeline](docs/architecture.md).

## Quick Start

All public Weft APIs live in pure C headers under [`include/weft/`](include/weft), ready for C, C++, or any engine runtime with C FFI support.

### 1. Host Side (C / C++)

```c
#include "weft/weft.h"
#include "weft/render_backend.h"

// Create the runtime and a View (on your host's logic / UI thread)
weft_runtime* runtime = NULL;
weft_runtime_create(NULL, &runtime); // enables system fonts and default View limits

weft_view_handle view = {0};
const weft_view_desc view_desc = {sizeof(view_desc), 0, 1920.0f, 1080.0f, 1.0f, 0};
weft_view_create(runtime, &view_desc, &view);
weft_view_load(runtime, view, &page_desc);

// Per-frame tick (logic thread): push state, advance animations, drain messages
weft_view_set_model(runtime, view, "player", 6, WEFT_VALUE_JSON, "{\"hp\":73}", 9);
weft_view_advance(runtime, view, host_time_seconds);
weft_view_drain_messages(runtime, view, on_page_message, host_ctx);

// Render thread: acquire an immutable snapshot and record into your GPU command list
weft_view_frame* frame = NULL;
weft_view_acquire_frame(runtime, view, &frame);
// -> weft_renderer_prepare_scene(...) -> weft_renderer_encode(...) -> weft_renderer_notify_submitted(...)
weft_view_frame_release(frame);
```

### 2. Page Side (JavaScript)

```js
// Subscribe to an engine-driven view model
const player = weft.engine.model('player');
player.subscribe(state => {
  hpBar.style.width = `${state.hp}%`;
});

// Emit fire-and-forget events or async RPC calls to the engine
attackBtn.addEventListener('click', () => weft.engine.send('combat.attack'));
const items = await weft.engine.call('inventory.load', { page: 1 });
renderInventory(items);
```

See [Engine Integration & Host Communication](docs/engine-communication.md) and [Render Backend Integration](docs/render-backend-api.md) for 3D world anchors, bidirectional GPU textures, and input routing.

## DevTools & Hot Reload

Weft ships ABI-identical **Release** (default, `WEFT_DEVTOOLS=OFF`) and **Dev** (`WEFT_DEVTOOLS=ON`) builds. Swap the Dev library during development to inspect running in-game UI directly from Chrome DevTools:

```sh
# 1. Launch your game with a DevTools listening port (no host code changes required)
WEFT_DEVTOOLS_LISTEN=9230 ./your_game

# 2. Paste the printed devtools:// URL into Chrome to inspect DOM, styles, and Console

# 3. Watch your local UI directory for instant live hot reload inside the game
node tools/devtools_watch.mjs 127.0.0.1:9230 path/to/ui/page

# 4. Run automated CSS compatibility checks or layout diffs against Chrome (CI-ready)
node tools/devtools_report.mjs 127.0.0.1:9230
node tools/devtools_compare.mjs 127.0.0.1:9230
```

Release builds exclude `src/devtools` at compile time, introducing zero networking code or debug symbols. See [DevTools & Dual-Configuration Delivery](docs/devtools.md).

## Quick Build

All third-party dependencies are version-pinned, checksum-verified, and vendored in `third_party/`—**the entire build runs completely offline**.

### Windows x64 (Visual Studio 2022 + CMake 3.25+)

```powershell
cmake --preset windows-msvc
cmake --build --preset windows-release --parallel
ctest --preset windows-release
```

> Installing the Vulkan SDK (`1.4.363.0`) automatically enables the Vulkan backend and shader cross-compilation pipeline. See [Building, Platforms & Testing](docs/building.md) for macOS, iOS, Android, and shared-library (`WEFT_BUILD_SHARED`) instructions.

## Repository Layout

| Directory | Description |
| --- | --- |
| `include/weft/` | Public C ABI headers: core runtime (`weft.h`), generic render backend, D3D11/D3D12/Vulkan/Metal adapters, external & exported texture extensions |
| `src/` | Runtime implementation: DOM, script bridge, style cascade, Yoga layout, text & BiDi shaping, scene builder, input, graphics backends, optional DevTools |
| `samples/` | Host integration samples: Windows multi-backend host, macOS / iOS Metal hosts, 3D in-game UI, and custom shader effects |
| `examples/` | UI example pages: animated SVG logo, React + Vite app, BiDi typography, animations, images, touch, KaTeX, and custom visual effects |
| `tests/` | Automated contract tests and Chrome pixel / geometry / hit-testing reference suites |
| `tools/` | Offline GPU texture cooker (`weft-cook`), DevTools hot-reload watcher, CSS compatibility reporter, Chrome layout diff tool, and reference generators |
| `third_party/` | Offline pinned third-party dependencies and license manifest |
| `docs/` | Architecture, integration, and platform technical guides |
| `assets/brand/` | Official transparent SVG and high-DPI PNG logo kit (color, dual-tone, monochrome white & black) |

## Documentation

*(Detailed technical guides under `docs/` are currently authored in Chinese.)*

| Guide | Overview |
| --- | --- |
| [System Architecture & Rendering Pipeline](docs/architecture.md) | Module layering, thread ownership, single-frame execution order, incremental updates, frame snapshots, and GPU lifetimes |
| [Engine Integration & Host Communication](docs/engine-communication.md) | C ABI lifecycle, events/RPC/view models, 3D world anchors, external textures, mouse/touch/IME/gamepad & spatial navigation |
| [Render Backend Integration](docs/render-backend-api.md) | D3D11 / D3D12 / Vulkan / Metal setup, command-list recording, fence synchronization, and custom backends |
| [3D In-Game UI (Exported Textures)](docs/ingame-ui.md) | Zero-copy exported texture rings, premultiplied linear output & automatic mipmaps, 3D surface raycast input |
| [GPU Compressed Textures & Offline Cooking](docs/gpu-textures.md) | KTX 2.0 (BC1/BC3/BC7, ASTC 4×4/6×6/8×8) pass-through, offline `weft-cook` CLI, Shipping asset cooking, and external compressed textures |
| [Web Standards Compatibility](docs/compatibility.md) | Supported HTML/DOM, CSS selectors & layout, visual effects, animations, image formats, BiDi/CJK typography, and JS frameworks |
| [Custom UI Shader Effects](docs/effects.md) | HLSL pixel effects, backdrop sampling (refraction / heat haze / frosted glass), offline compilation, and runtime registration |
| [DevTools & Dual-Configuration Delivery](docs/devtools.md) | Dev / Release ABI-identical builds, Chrome DevTools inspection, hot reload, and automated CI diagnostics |
| [Building, Platforms & Testing](docs/building.md) | Windows / macOS / iOS / Android build setup, CMake options, offline dependencies, and automated tests |

## Core Third-Party Dependencies

Weft vendors and locks the following mature open-source components (full versions and licenses in [`third_party/manifest.json`](third_party/manifest.json)):

- **JavaScript Engine**: [QuickJS-ng](https://github.com/quickjs-ng/quickjs)
- **Layout Engine**: [Yoga](https://yogalayout.dev/)
- **Text & Shaping**: [HarfBuzz](https://harfbuzz.github.io/) · [FreeType](https://freetype.org/) · [SheenBidi](https://github.com/Tehreer/SheenBidi) · [libunibreak](https://github.com/adah1972/libunibreak)
- **Image Decoding**: [libjpeg-turbo](https://libjpeg-turbo.org/) · [libwebp](https://chromium.googlesource.com/webm/libwebp) · [lodepng](https://lodev.org/lodepng/) (plus a built-in zero-dependency KTX 2.0 codec)
- **Offline Texture Compression (linked only into `weft-cook` and tests, never runtime libraries)**: [bc7enc_rdo](https://github.com/richgel999/bc7enc_rdo) · [astc-encoder](https://github.com/ARM-software/astc-encoder)

## Engine Plugins

| Engine | Repository | Supported Features |
| --- | --- | --- |
| **Unreal Engine 5** | [weft-unreal](https://github.com/JiahaoLi01/weft-unreal) | Win64 · D3D12 RHI / RDG & Slate, keyboard/mouse/IME/gamepad, custom shader effects, DevTools & editor panels |
| **Unity 6** | [weft-unity](https://github.com/JiahaoLi01/weft-unity) | Win64 · D3D11 / D3D12 / Vulkan, Input System & Input Manager, custom shader effects, DevTools & Inspector |
| **Godot 4** | [weft-godot](https://github.com/JiahaoLi01/weft-godot) | Win64 · GDExtension, Forward+ / Mobile (Vulkan & D3D12), `WeftView` control & Variant signal bridge |

## License

Weft is licensed under the **[Weft License (MIT License with Commercial Game Attribution)](LICENSE)**. See [`LICENSE`](LICENSE) for the authoritative legal text:

- **Commercial Games**: Free to use, modify, and ship closed-source under MIT terms—the only additional requirement is displaying the official Weft logo in **either** your game's **startup splash screen** or **ending credits** (ready-to-use transparent static assets are in [`assets/brand/`](assets/brand), and the animated version is in [`examples/logo/`](examples/logo); scaling and light/dark/monochrome adaptation are permitted; About/Legal and text-only `"Powered by Weft"` fallbacks apply where needed; written waivers are available for publisher/IP-restricted titles).
- **Non-Commercial Games**: Free indie games, student projects, game jams, open-source games, and donation-only freeware are governed purely by the **standard MIT License** with no logo display requirement.
- **All Non-Game Uses**: Learning, education, research, data visualization, automotive/HMI, industrial, enterprise, desktop, mobile, and web applications are governed purely by the **standard MIT License** with no logo or visible UI attribution requirement.
- **Third-Party Components**: Bundled dependencies under `third_party/` remain under their respective upstream licenses ([`third_party/manifest.json`](third_party/manifest.json)) and are not subject to the commercial game logo clause.
