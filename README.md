# Intra-frame Trail

Intra-frame Trail is a KWin effect that renders a single-frame companion trail behind the system pointer without discarding intermediate high-polling-rate mouse samples, improving visual smoothness and click accuracy. It provides two independent trail modes that can be toggled separately or layered together—a **discrete cursor array** (drawing every pointer sample within the frame) and a **1-frame motion blur trail** (a continuous motion-blurred streak along the frame's path)—plus an optional `HideSystemCursor` mode where KWin's system cursor is hidden so each renderer draws its own complete cursor and trail.

The following is a demonstration video; the right side shows the view with this KWin effect enabled:

https://github.com/user-attachments/assets/b65f0f27-ce55-4336-ac58-59105d327ec2

## Requirements

- **Plasma 6 / KWin 6.8.x**
- **OpenGL-capable compositor** (the effect renders with OpenGL)

The source uses the effect API of the 6.8 series, so any 6.8 point release builds it. `CMakeLists.txt` requires `KWin 6.8`, and the exact version pin comes from KWin itself: `config-kwin.h` embeds the full version in the plugin IID (e.g., `org.kde.kwin.EffectPluginFactory6.8.3`), which KWin compares against its own version before instantiating anything. The KWin development headers must therefore match the running KWin **exactly**, and the effect must be rebuilt after every KWin upgrade—for example, a 6.8.2 build will not load on 6.8.3 (see [Pitfalls](#pitfalls)).

## Installation

There is no distribution package yet, so the effect is compiled from source and installed system-wide. KWin loads the plugin from Qt's plugin directories, which on most distributions requires an install prefix of `/usr`.

### Install the build dependencies

The effect itself only uses the KWin effect API, but KWin's CMake package requires its own full development set: Qt 6 (`Core`, `Gui`, `Widgets`, `DBus`, `Quick`), KF6 (`Config`, `CoreAddons`, `WindowSystem`), `libepoxy`, `libdrm`, Vulkan, and `wayland-server`. CMake refuses to configure until every one of them is present, so install the full set even though most of them look unrelated to a cursor effect.

**Ubuntu / Debian (Plasma 6)** — use a release that ships KWin 6.8.x, such as Debian forky/sid or KDE neon (Debian trixie ships 6.3, which this effect does not load on):

```bash
sudo apt install cmake extra-cmake-modules build-essential \
    qt6-base-dev qt6-declarative-dev \
    libkf6config-dev libkf6coreaddons-dev libkf6windowsystem-dev \
    kwin-dev libepoxy-dev libdrm-dev libvulkan-dev libwayland-dev
```

**Arch Linux** — the KWin headers and CMake files are inside the `kwin` package; there is no separate `-devel` package:

```bash
sudo pacman -S --needed base-devel cmake extra-cmake-modules \
    kwin qt6-base qt6-declarative \
    kconfig kcoreaddons kwindowsystem \
    libepoxy libdrm vulkan-headers vulkan-icd-loader wayland
```

**Fedora**:

```bash
sudo dnf install cmake gcc-c++ extra-cmake-modules \
    qt6-qtbase-devel qt6-qtdeclarative-devel \
    kf6-kconfig-devel kf6-kcoreaddons-devel kf6-kwindowsystem-devel \
    kwin-devel libepoxy-devel libdrm-devel \
    vulkan-loader-devel wayland-devel
```

Install the KWin development package from the same repository as the running Plasma so that its version matches the running KWin exactly: a 6.8.2 header set cannot build a plugin for 6.8.3 (see [Pitfalls](#pitfalls)).

### Download the source and build

The install prefix must be `/usr`, the same prefix as the system Qt. KWin searches the Qt plugin directories, which do not include `/usr/local`, so a build configured without a prefix installs to a location KWin never scans and the effect stays invisible in System Settings.

```bash
# 1. Get the source
git clone https://github.com/rainac1/kwin-effect-intra-frame-trail.git
cd kwin-effect-intra-frame-trail

# 2. Configure (the prefix must be /usr)
cmake -B build -S . -DCMAKE_INSTALL_PREFIX=/usr -DCMAKE_BUILD_TYPE=Release

# 3. Build
cmake --build build -j"$(nproc)"

# 4. Install into the system (requires root)
sudo cmake --install build
```

Installation places the compiled `.so` in Qt's KWin effect directory, for example:
- Fedora: `/usr/lib64/qt6/plugins/kwin/effects/plugins/trail.so`
- Debian / Ubuntu: `/usr/lib/x86_64-linux-gnu/qt6/plugins/kwin/effects/plugins/trail.so`

The plugin metadata (`src/metadata.json`) is embedded directly into the `.so`; no separate JSON or `.desktop` file is installed.

> **Note:** AUTOMOC cannot see the file name inside the `KWIN_EFFECT_FACTORY` macro, so if you edit `src/metadata.json`, the embedded metadata is not regenerated automatically. Clear the autogen directory before rebuilding:
> ```bash
> rm -rf build/src/trail_autogen
> ```

### Enable the effect

Installing does not enable the effect. Switch it on in System Settings:

1. Open **System Settings**.
2. Go to **Window Management → Desktop Effects**.
3. Find **Intra-frame Trail** in the list and tick its checkbox.
4. Click **Apply**.

Clicking **Apply** loads the effect into the running compositor via D-Bus (`loadEffect`), so no logout is needed for a first-time install. The same can be done from the command line:

```bash
kwriteconfig6 --file kwinrc --group Plugins --key trailEnabled true
gdbus call --session --dest org.kde.KWin --object-path /Effects \
    --method org.kde.kwin.Effects.loadEffect trail
```

`qdbus org.kde.KWin /KWin reconfigure` is not part of this and does not help: it re-reads KWin's own settings (options and window rules) but never calls the effect loader, so it neither rescans plugin directories nor loads the effect.

To query what the running compositor sees:

```bash
gdbus call --session --dest org.kde.KWin --object-path /Effects \
    --method org.kde.kwin.Effects.isEffectSupported trail
gdbus call --session --dest org.kde.KWin --object-path /Effects \
    --method org.kde.kwin.Effects.isEffectLoaded trail
```

## Apply a rebuild

Installing a new build does not change what a running KWin executes. Qt's plugin loader caches a plugin by path, so `unloadEffect` + `loadEffect` re-creates the effect from the same mapping instead of reading the file again. A rebuilt `.so` therefore only runs in a new compositor process: **log out and back in** after `sudo cmake --install build`. `qdbus org.kde.KWin /KWin reconfigure` does not reset that cache and does not reload the plugin.

## Pitfalls

1. **Plasma 5 and Plasma 6 are incompatible.**
   Plasma 6 moved KWin to Qt 6 and rebuilt its internals, so a C++ effect written for Plasma 5 does not load on Plasma 6, and vice versa. Build the branch that matches your Plasma major version.

2. **KWin has no stable C++ plugin ABI.**
   Even within Plasma 6, a point release can change an internal API and break an existing effect or crash KWin. On top of the ABI, this effect carries a hard version guard: the factory IID embeds KWin's full version (e.g., `org.kde.kwin.EffectPluginFactory6.8.3`), and KWin refuses to instantiate a plugin built against a different one. After a KWin update, the symptom is usually just "the effect disappeared" because the mismatch is logged at debug level. Rebuild against the matching KWin development package (`kwin-devel` on Fedora, `kwin-dev` on Debian/Ubuntu, `kwin` on Arch).

3. **The install prefix trap.**
   A build configured without `-DCMAKE_INSTALL_PREFIX=/usr` defaults to `/usr/local`, and KWin's plugin search covers the system Qt plugin directories under `/usr`, not `/usr/local`. `sudo cmake --install build` succeeds, but the effect never appears in Desktop Effects. Always pass `-DCMAKE_INSTALL_PREFIX=/usr`.

4. **The compositor keeps the `.so` it started with.**
   Rebuilding and installing updates the file on disk, not what the running KWin executes. Log out and back in (see [Apply a rebuild](#apply-a-rebuild)). `qdbus org.kde.KWin /KWin reconfigure` does not help—it never reaches the effect loader.

## Configuration

`~/.config/kwinrc`:

```ini
[Plugins]
trailEnabled=true

[Effect-trail]
Enabled=true
HideSystemCursor=false
BlockDirectScanout=false
IncludeInCapture=true

MotionBlurEnabled=false
MotionBlurOpacity=1.0

ArrayEnabled=false
MaxSamples=256
Fade=true
FadeMode=geometric
FadeBase=1.618
```

Both trail modes are always exactly one frame long: each composited frame collects every pointer sample produced since the previous frame and dispatches them to two independent renderers. By default (`HideSystemCursor=false`), neither mode draws a sharp copy of the current cursor—both mask out the real cursor's alpha silhouette so they act strictly as companions to KWin's hardware or software cursor. When `HideSystemCursor=true` is enabled, the effect hides KWin's system cursor so each enabled renderer performs its own complete render: the cursor array draws the head cursor at full opacity like a software cursor (naturally leaving only the head cursor when stationary), while motion blur renders the full unmasked motion-blur streak with no crisp head cursor while moving (and converges smoothly to a crisp cursor when stationary).

#### General

- `Enabled` (`true` by default): Master runtime switch, separate from `[Plugins] trailEnabled`. Lets you pause or resume the effect live via `reconfigureEffect` without unloading the plugin or restarting the session.
- `HideSystemCursor` (`false` by default): Hides KWin's hardware/software system cursor while at least one trail renderer is active, letting each renderer perform its own complete rendering without head masking:
  - **Cursor array (`ArrayEnabled=true`):** Renders the head cursor itself at full opacity (`k = 0`) on top of the trail samples like a system software cursor; when stationary, naturally renders only that single head cursor.
  - **Motion blur (`MotionBlurEnabled=true`):** Renders the complete unmasked 1-frame motion-blur trajectory with **no** crisp head cursor while moving; when stationary (no displacement), the zero-length path naturally converges back into a crisp cursor at opacity `min(MotionBlurOpacity, 1.0)`.
  - Note: Hiding the system cursor disables the hardware cursor plane and blocks fullscreen direct scanout while a non-blank cursor is visible (blank client cursors still allow direct scanout). During adaptive sync (VRR), the trail still stands down and only the stationary crisp cursor is rendered.
- `BlockDirectScanout` (`false` by default): Keeps KWin's hardware cursor plane and fullscreen direct scanout intact on normal composited desktops (when `HideSystemCursor=false`). Set to `true` only if you want trails drawn over fullscreen direct-scanout windows (such as fullscreen videos or games), at the cost of pulling those windows and the cursor off their hardware planes while moving.
- `IncludeInCapture` (`true` by default): Renders active trails into PipeWire screencasts (OBS, Spectacle video, screen sharing) and screenshots using an isolated, non-destructive sample history and per-capture-view damage tracking, without disturbing physical outputs. Tiny targets such as 1×1 color pickers are always excluded. Set to `false` to omit trails from captures.

#### Motion blur

- `MotionBlurEnabled` (`false` by default): Independently toggles the 1-frame continuous motion blur trail. Enable at least one trail mode (`MotionBlurEnabled` or `ArrayEnabled`) to render a trail. It follows the pointer's actual path within the frame, stitches seamlessly head-to-tail across adjacent frames (breaking cleanly across pointer warps or VRR), and layers **on top of** the cursor array when both modes are enabled.
- `MotionBlurOpacity` (`1.0` by default, any value `>= 0.0`): Multiplier for the motion blur trail's opacity (setting `0.0` effectively disables motion blur output).
  - `1.0` preserves the cursor's total integrated luminance and alpha coverage as it spreads over the entire distance `L` traveled in that frame (`alpha coverage ≈ effective cursor width along the motion direction / L`). Because a standard arrow cursor is only a few pixels wide and a fast flick easily covers 100+ px per frame, `1.0` can appear very faint—especially a dark cursor over a bright background.
  - Values `< 1.0` make the blur subtler; values `> 1.0` (e.g., `2.0`–`5.0`) boost visibility to compensate for the faintness of `1.0`, while capping alpha coverage at `1.0` before masking out the real cursor head so slow-moving regions preserve the original cursor color without exceeding full opacity (clamping coverage to `[0, 1]`).
  - When `HideSystemCursor=true`, the converged stationary cursor uses `min(MotionBlurOpacity, 1.0)`: values `< 1.0` are applied to the stationary cursor as well, while values `> 1.0` cap at `1.0` so drop shadows and anti-aliased edges stay faithful to the system cursor.

#### Cursor array

- `ArrayEnabled` (`false` by default): Independently toggles the discrete cursor array trail, which draws a copy of the cursor at every pointer position sampled during the frame (layered underneath the motion blur when both modes are enabled). Enable at least one trail mode (`ArrayEnabled` or `MotionBlurEnabled`) to render a trail.
- `MaxSamples` (`256` by default, clamped to `1`–`1024`): Upper bound on how many cursor copies the array renderer draws per frame, keeping per-frame GPU vertex and fill cost bounded on ultra-high-polling-rate mice (e.g., 4–8 kHz). When more samples arrive in a frame, the newest ones closest to the pointer are kept. This limit applies only to the cursor array and does not truncate the motion blur trajectory.
- `Fade` (`true` by default): Enables width-of-zero hierarchical opacity so sparser coarse-level copies remain visually prominent while denser intermediate samples fade progressively, keeping high-polling-rate trails legible instead of merging into an opaque ribbon. Across the frame's `n` cursors (numbered `0` to `n - 1` from newest to oldest, with the current cursor head at `k = 0`, level `0`, opacity `1.0`—either KWin's system cursor or the array's own head copy when `HideSystemCursor=true`), `m = floor(log2(n - 1)) + 1` and `v = ctz(k)` (`2^v = lowbit(k)`) map cursor `k` (`1 <= k <= n - 1`) to level `L = m - v` (`1 <= L <= m`), each with linear opacity weight `p(L)`:
  - `FadeMode=geometric` (default): `p(L) = pow(FadeBase, -L)`, defaulting to `FadeBase=1.618` (clamped to `1.0`–`16.0`).
  The final opacity applies fixed 2.2 inverse-gamma compensation `pow(p(L), 1 / 2.2)` to compensate for blending directly in a gamma-encoded (non-linear) framebuffer (with `FadeBase=1.618`, `1.618^(1/2.2) ≈ 1.2445`). Setting `Fade=false` or `FadeBase=1.0` draws every copy at full opacity.

KWin re-reads `[Effect-trail]` settings when `kwinrc` changes (or immediately via `gdbus call --session --dest org.kde.KWin --object-path /Effects --method org.kde.kwin.Effects.reconfigureEffect trail`); the `[Plugins] trailEnabled` switch is only read at session start (see [docs/USAGE.md](docs/USAGE.md)).

## Files

| Path | Purpose |
| :--- | :--- |
| `src/trailsample.{h,cpp}` | Sample ring buffer, non-destructive history, cursor geometry |
| `src/trailrenderer.h` | Shared per-frame input and render context contracts |
| `src/arraytrailmath.{h,cpp}` | Width-of-zero hierarchical opacity math for the cursor array |
| `src/arraytrailrenderer.{h,cpp}` | Independent batched OpenGL renderer for the cursor array trail |
| `src/motionblurmath.{h,cpp}` | 1-frame polyline stitching, warp breaking, simplification, swept bounds |
| `src/motionblurrenderer.{h,cpp}` | Independent Multi-Tap Gather motion blur renderer |
| `src/traileffect.{h,cpp}` | `Effect` + `InputEventSpy`, cursor texture cache, damage orchestration |
| `src/main.cpp` | Plugin factory |
| `src/metadata.json` | Embedded plugin metadata |
| [docs/USAGE.md](docs/USAGE.md) | Discovery, configuration, troubleshooting |
| [docs/DESIGN.md](docs/DESIGN.md) | Design and API research |

## Notes

- **Plugin ID:** The plugin ID is the file name (`trail.so`), not a field in `metadata.json`.
- **System cursor role:** By default (`HideSystemCursor=false`), this effect renders only the trailing companion behind the pointer and never draws a sharp replacement cursor itself:
  - **Hardware cursor** (default, `BlockDirectScanout=false`): KWin keeps the real pointer on its dedicated hardware cursor plane on top of the trail with minimal latency, providing the sharp cursor head while this effect supplies the trail behind it.
  - **Software cursor** (e.g., `BlockDirectScanout=true`, nested sessions, or cursor-included captures): KWin composites the sharp pointer into the scene, and the trail masks out the pointer's alpha silhouette (`1 - α_cursor`) so it sits cleanly behind without overdrawing it.
  - **Hidden system cursor (`HideSystemCursor=true`):** The effect hides KWin's system cursor via `hideCursor()` and each enabled renderer draws its own complete cursor representation—the array renderer draws the head cursor at `k = 0` on top of trailing samples (1 head cursor when stationary), while the motion blur renderer draws the full unmasked motion-blur streak with no crisp head cursor while moving (converging to a crisp cursor when stationary).
  - **No cursor** (externally hidden or blank cursor, or captures that exclude the pointer): when the system cursor is blank (or externally hidden while `HideSystemCursor=false`) the effect stands down, and cursor-excluded captures show only the trail.
- **Color management:** Both trail modes convert the sRGB cursor into the output's color description, so they follow display brightness, Night Light, and HDR settings the same way the composited pointer does in both SDR and HDR modes.
- **Erasing frame:** The effect keeps one repaint scheduled while a trail is on screen. Because trails are drawn on top of the scene, they only disappear when a later frame repainting the region they were drawn into; while the pointer moves, motion events schedule those frames anyway, but once it stops nothing else produces damage and the last frame's trail would stay behind until something else repainted that area. When `HideSystemCursor=true`, only frames that actually drew a trail schedule that follow-up repaint, so once the pointer settles into a stationary cursor the compositor goes idle with zero extra frames.
- **Screenshots and screencasts:** Enabled by default (`IncludeInCapture=true`), so PipeWire recordings and screenshots include the trail without affecting the physical display's refresh rate or damage tracking. Set `IncludeInCapture=false` to omit the trail from captures, or `TRAIL_KWIN_SELFCHECK=1` to log pixel readback diagnostics on output passes.
- **Multi-monitor & mixed scaling:** Every output gets the trail, including on multi-monitor and mixed-scaling setups—each output has its own sample buffer and damage, so one monitor being painted first does not consume the samples of the others.
- **Shake Cursor:** Shake Cursor magnifies the pointer on fast back-and-forth motion, which is the exact motion that reveals a trail. To disable it:
  ```bash
  kwriteconfig6 --file kwinrc --group Plugins --key shakecursorEnabled false
  ```
- **Adaptive Sync (VRR):** Set Adaptive Sync to **Automatic** or **Off** rather than **Always**. The trail is not drawn while a frame is presented in adaptive sync mode: on **Always**, that is every frame; on **Automatic**, it is only the windows that request it, so the trail remains active everywhere else. VRR drops the display's refresh rate to the content's rate (e.g., a 60 fps video on a 120 Hz display drops it to 60 Hz). Drawing the trail at that lowered rate makes the stepping obvious, so the effect stands down until the display returns to its native rate (when `HideSystemCursor=true`, the trail still stands down while a crisp stationary cursor continues to render so the pointer stays visible). (The pointer stutters in that situation with the effect disabled as well, so the effect is not the cause.)
- **Never run `kwin_wayland --replace`** or restart the display manager in your live session; that is how the desktop goes black and windows are lost. To test a freshly built plugin safely, start a nested KWin instead (see [docs/USAGE.md](docs/USAGE.md#nested-session)).

## Author

`rainac1` `<rainandcap@gmail.com>` — design, implementation, and packaging.

The KWin effect API and the headers this plugin builds against are the work of the KDE community and are used here, not claimed. Third-party reference checkouts (KWin sources and headers, kept out of the repository) retain their own copyright notices.

## License

Copyright (C) 2026 rainac1 `<rainandcap@gmail.com>`

`GPL-3.0-only`. The effect includes KWin headers and links `libkwin`; both are `GPL-2.0-or-later`, whose "or later" clause allows the combination to be used under `GPL-3.0`. Qt 6 is available under `GPL-3.0` as well, so the whole work is licensed as `GPL-3.0-only`. The full text is in [LICENSE](LICENSE). The grant is version 3 only, not "or any later version": the "or later" wording inside `LICENSE` belongs to the FSF's sample notice for applying the license, not to this project.
