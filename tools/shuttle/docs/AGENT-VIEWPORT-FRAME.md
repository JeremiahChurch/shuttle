# Agent viewport frame

An explicit agent or CDP viewport can be smaller than the browser window.
Shuttle honors that request; it does not choose a fixed smaller viewport by
default. `SessionManager::AllocateTab` applies emulation only when the caller
supplies dimensions. `ViewportEmulator::Apply` sends
`Emulation.setDeviceMetricsOverride`, the same command used by agent-browser's
`set viewport` command.

[agent-browser's viewport implementation](https://github.com/vercel-labs/agent-browser/blob/v0.38.2/cli/src/native/browser.rs#L1677-L1729)
sends the supplied dimensions through CDP and also tries to resize the window's
content area. A failed or filtered window resize can leave the window larger
than the page. This confirms the mechanism, without identifying which command
created a particular historical screenshot. Starting a recording does not by
itself establish who chose its viewport.

## Browser chrome

`ContentsWebView` owns an inert, transparent, layered `AgentViewportFrame` above
the native page. A blue outline marks the emulated visible region, unused
space is shaded, and a badge shows its requested dimensions in DIPs. For an
agent tab the badge also shows the stable agent id, for example
`agent viewport 1440 x 900, tab: agent-example`. The id identifies the tab's
owner. CDP does not identify which connected client sent an override, so the
badge does not claim that the owner was necessarily its sender. Overrides on
ordinary tabs are labeled `CDP viewport`.

The frame uses a passive copy of the effective CDP metrics, including
`dontSetVisibleSize`, zero dimensions and the content scale. It resolves
unspecified dimensions against the native view, then scales and clips the
painted region at the native origin. The badge reports logical dimensions
before the paint scale and includes a nondefault scale. It remains accurate
when a window resize expands the native view while the renderer keeps its
emulated size. It disappears on clear, detach, an empty content area, or when
the emulated region fills the available area. There is no frame without an
explicit viewport override. When a gutter is too narrow for the badge, the
badge occupies a small part of the page in browser chrome.

The new read-only getter and observer expose existing emulation state. They do
not send CDP commands, resize the page, insert DOM, change the renderer's
background or change input coordinates. Clearing emulation without a live
renderer also clears stale state. Set, clear, tab switch, render-view readiness
and native/window resize events refresh the frame.

`Page.captureScreenshot`, `Page.startScreencast` and Shuttle's `capture-tab`
capture the renderer's surface, below this browser-owned layer. The frame is
therefore excluded from page captures. An operating-system window capture
includes browser chrome and will include it.

## Verification

Chromium's normal unit/browser test targets are pruned in this fork. The
standalone unit test compiles the production geometry header using an existing
Linux build's compiler, flags, generated headers and geometry library. It
also links Chromium's allocation-token fallback objects when the build uses
that instrumentation, preserving the production compile flags. It
writes only a temporary test object and executable, then removes them. It does
not build, launch or connect to a browser. From `tools/shuttle/`, with
`depot_tools` on `PATH`:

```sh
python3 scripts/test-agent-viewport-frame-geometry.py /path/to/synced/src/out/Build
```

The test covers absence and clearing of an override, missing views, equal and
larger viewports, the narrow-page case, expanded native views after window
resize, clipping on either axis, offset origins, scale, partial-dimension
overrides, and label placement in right, bottom and narrow gutters. It cannot verify native layer stacking or captures.

For a full build, use a dedicated, dependency-synchronized gclient checkout
with this commit applied. From that checkout's `tools/shuttle/`:

```sh
SHUTTLE_OUT_DIR=AgentViewportFrame SHUTTLE_LOCAL_JOBS=2 scripts/build-linux.sh release
```

A new output directory needs a cold build. Do not share another checkout's
output directory: Siso caches use absolute paths. Do not install the candidate
or restart a shared browser to test this change.

After building, run the existing headless probes against the candidate using
their isolated-profile launcher:

```sh
scripts/smoke-all.sh ../../out/AgentViewportFrame/shuttle --mode headless
```

For the visual check, launch the candidate manually with a fresh temporary
`--user-data-dir`, `--remote-debugging-port=0` and `--window-size=2000,1200`.
Use only that candidate's port from its own `DevToolsActivePort`. Create one
test agent, session and blank tab through MCP, then use only its session CDP
endpoint. Do not connect tests to an installed or shared browser.

- With no override, verify there is no frame. Use a plain local page whose
  content fills its viewport.
- Send `Emulation.setDeviceMetricsOverride` with `width:1113`, `height:900`,
  `deviceScaleFactor:0` and `mobile:false`. Verify the frame, dimensions,
  agent id and shaded gutters. Repeat with MCP `set-tab-viewport`.
- Resize the window, switch to an ordinary tab and back, navigate and detach
  the tab into another window. Verify the frame follows that tab's bounds.
- Test width-only and height-only gutters, equal/larger overrides, and a narrow
  gutter. Repeat with `dontSetVisibleSize:true`, `scale:0.5`, width or height
  zero, and host display scaling enabled.
- Compare `innerWidth`, `innerHeight` and `Page.getLayoutMetrics` with the
  override's expected values. Verify page input remains aligned.
- Capture the page with `Page.captureScreenshot`, `capture-tab` and
  `Page.startScreencast`. Verify every result excludes the frame and badge.
  Compare with a native window screenshot, which must include them.
- Send `Emulation.clearDeviceMetricsOverride`. Verify immediate removal.
  Repeat after a renderer crash/reload and after CDP detachment.

The native visual and capture checks require a linked candidate. Passing the
geometry test or syntax checks alone does not complete them.
