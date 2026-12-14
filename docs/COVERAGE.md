# libX11 API Coverage

The library exports 680 public API symbols (647 core Xlib entry points plus 33 GLX symbols compiled in when `GLX=1`), listed in [`tests/api-symbols.txt`](../tests/api-symbols.txt).
The exported manifest is enforced by `make symbol-coverage`;
per-subsystem behavior is checked by `make check`.
End-to-end behavior of real Xlib workloads is exercised through the replay harness documented in [`UI-REPLAY.md`](UI-REPLAY.md).

The status column uses three buckets:

- *Functional*: the documented Xlib behavior is implemented for the cases the in-tree examples and tests exercise.
- *Partial*: the entry points exist and do useful work, but parts of the Xlib contract are not implemented.
  The Notes column says which.
- *Stub*: the symbol exists for link compatibility but returns a conformant unsupported result.

| Area                     | Status     | Notes |
|--------------------------|------------|-------|
| Display lifecycle        | Functional | `XOpenDisplay`, default screen and visual, `ConnectionNumber` for `select()` integration. |
| Windows                  | Functional | Creation, mapping, hierarchy, attribute queries, destruction, debug introspection. |
| Drawables and GCs        | Functional | Lines, points, rectangles, polygons, single and batched arcs, text, line attributes, foreground/background, clip rectangles, and GC raster functions for solid point/line/rectangle/polygon draws. |
| Pixmaps                  | Functional | `XCreatePixmap`, `XCopyArea`, double-buffering patterns. |
| Images                   | Functional | `XCreateImage` / `XPutImage` / `XGetImage` for ZPixmap and bitmap formats. |
| Events                   | Functional | Expose, key, button, motion, configure, enter/leave, focus, client message, mapping notify. |
| Input                    | Functional | Keyboard and pointer state, keysym mapping, modifier translation. |
| Atoms                    | Functional | Stable per-display identity for `XInternAtom`, predefined atoms, `XGetAtomName`. |
| Properties               | Partial    | `XChangeProperty`, `XGetWindowProperty`, ICCCM and `_NET_WM_*` hints used by GTK probes. `XSetWMProtocols` and `XGetWMProtocols` round-trip the `WM_PROTOCOLS` property. |
| Colors                   | Functional | `XAllocColor`, `XAllocNamedColor`, standard color database, colormap defaults. |
| Fonts and text           | Functional | `XLoadQueryFont`, text width queries, `XDrawString` / `XDrawString16`, SDL2_ttf backing. |
| Cursors                  | Functional | Standard cursor shapes, pixmap cursors. |
| Regions                  | Functional | Rectangle-list regions, set operations, GC clip regions. |
| Selections               | Partial    | ICCCM per-display ownership tracking. `CLIPBOARD` text targets are bridged for *reads* via `SDL_GetClipboardText`; X11 ownership is not pushed back to the SDL clipboard. |
| X Resource Manager       | Partial    | `XrmGetStringDatabase`, `XrmGetResource`, `XrmParseCommand` handle simple `name.resource: value` records with tight (`.`) and loose (`*`) bindings. |
| Geometry and bitmap I/O  | Functional | Xorg `XParseGeometry`; `XReadBitmapFile` / `XWriteBitmapFile` round-trip XBM payloads. |
| MIT-SHM                  | Partial    | `XShmQueryExtension` returns `True`; `XShmAttach`/`XShmDetach` succeed without a real SHM segment; `XShmPutImage`/`XShmGetImage` route to the regular image APIs; `shared_pixmaps` is reported `False`. |
| XSync, XShape            | Stub       | Conformant unsupported returns (`False` / `BadImplementation` / `None`). |
| GLX, Xcms, input methods | Stub       | Quiet capability probes; deeper calls log via `WARN_UNIMPLEMENTED` in debug builds, or in release builds when `LIBX11_COMPAT_WARN_UNIMPLEMENTED` is set. |

## Surface notes worth knowing before porting

- `_NET_WM_WINDOW_TYPE` of `menu`, `dropdown`, `popup`, `tooltip`, `splash`, `dock`, `notification`, or `combo` drops the SDL window border, so override-redirect-style behavior approximates a real window manager.
- `_MOTIF_WM_HINTS` synthesizes a permissive default reply when the property is unset;
  clients that set their own hints get the stored value back verbatim.
- `_XSETTINGS_SETTINGS` on the root window publishes a minimal payload (`Gtk/FontName`, `Xft/DPI`, `Net/IconThemeName`) so GTK probes do not fall back to placeholder values.
- Mouse wheel input surfaces as `Button4` / `Button5` (vertical) and `Button6` / `Button7` (horizontal) `ButtonPress` events with the current modifier state, matching Xorg server convention.
- GC raster functions (`GXclear` through `GXset`) are supported for solid `XDrawPoint` / `XDrawPoints`, `XDrawLine` / `XDrawLines` / `XDrawSegments`, `XFillRectangle` / `XFillRectangles`, and `XFillPolygon` through a software read-back, mutate, and blit path when SDL has no direct renderer equivalent.
- Large solid `XDrawArc` / `XFillArc` calls route through the in-tree arc-to-cubic path accelerator and scanline raster path.
  Small `LineSolid` one-pixel arcs stay on the legacy point renderer to avoid regressing tiny primitive overhead, but `ArcChord` fills, dashed line styles, and any `lineWidth > 1` are always routed through the path accelerator so the legacy pie-only / dotty fallbacks never run.
  Wide solid strokes and `LineOnOffDash` / `LineDoubleDash` use the path stroke expansion for line, segment, rectangle, polyline, and large arc drawing.
  The stroke outline builder honors `JoinMiter` (with the X11 default miter-limit of 10), `JoinBevel`, `JoinRound`, and `CapButt` / `CapRound` / `CapProjecting`.
  Polygon region creation shares the same path edge/span builder and uses pixman region union for final storage.
  Tile, stipple, non-solid fill, and non-copy raster ops still use the pre-accelerator drawing paths.

## Compatibility limits

Because the library runs in-process, several X server facilities have no direct equivalent and behave conservatively rather than failing:

- There is no X socket protocol, no separate window manager process, and no cross-process resource ownership.
  APIs that would otherwise query those facilities return local SDL-backed defaults or explicit unsupported results.
- Server-side access control, network-transparent selection ownership, grabs, and save sets are not implemented.
- Color management conversion (Xcms) is stubbed;
  clients that depend on ICC profiles or device-color spaces must convert outside the library.
- Full clipping-region semantics are approximated by rectangle-list regions and SDL clip rects.
  Complex clip paths used by some renderers may render with reduced fidelity.
- Performance is bounded by SDL2's renderer and software-surface paths.
  Pixmap-heavy clients run best when they reuse pixmaps and minimize `XGetImage` round-trips.

Capability probes are intentionally quiet so that downstream code does not need to be modified to silence warnings.
Deeper unsupported calls log through `WARN_UNIMPLEMENTED`, which makes missing behavior actionable without log spam.
Debug builds always emit the hit; release builds stay a no-op by default but log on demand when the `LIBX11_COMPAT_WARN_UNIMPLEMENTED` environment variable is set to a non-empty, non-`0` value.
This opt-in path surfaces unimplemented-call coverage against a real app without a debug rebuild.

## Historical compatibility audit

The task IDs below refer to the local backlog.

Keyboard: COMPAT2, X9, STUB4 (after X4; COMPAT2 reuses its helpers).
Input methods / wide-char text: X7, COMPAT1 (owns the shared _XIM struct), LW4.
Colour: COMPAT3, STUB5. Extensions and stubs: LW1, STUB1-STUB3, IMG1. Toolkit: TK1+TK2, TK6, TK9.
Events: E1.

Studied externals/libw11 (LGPL 2.1 Win32 X11 emulation, X11R6-era, an in-process
serverless compat layer like this one). It is shallower and older than this tree:
most entry points are _xtrace stubs returning 0, and its few real bodies are
worse (XStringListToTextProperty drops the NUL separators and concatenates every
string; XAllocColorCells fabricates i*10 pixels; XLookupString is keycode&0xFF;
XGetErrorText/XFetchName/XQueryKeymap are empty stubs). The comparison
highlighted W4, X4, X9 and AC1, which were open at the time.

The one durable signal is coverage. libw11's exports.def lists 20 public Xlib
symbols this tree lacks entirely (not just from tests/api-symbols.txt, but from
the whole source). Dropping the obsolete (XGetZoomHints/XSetZoomHints), the
serverless (XSetAuthorization), and extension-author internals
(XAddToExtensionList / XEHeadOfExtensionList / XFindOnExtensionList /
XFreeExtensionList) leaves the reachable gaps recorded in that backlog.
Each remaining symbol is one a real Xt/Motif/Xaw workload can plausibly hit.
Confirm a caller or a replay missing-call gate before working on deferred items.

Caveat the export diff over-counts: some "missing" public symbols are macro-provided
by the headers, not real gaps. XAddPixel (originally LW2) is the example -- it is a
Xutil.h macro dispatching through image->f.add_pixel, which is already wired to a real
impl, so it works in every compiling client without any export. Treat an absent
export symbol as a gap only after confirming the header does not already macro-provide
it. Likewise part of LW4's family (XGetOMValues/XOMOfOC/XSetOCValues/XGetOCValues)
already exists as stubs.

Toolkit layering: Xft and fontconfig are reimplemented in-tree (src/xft.c, src/font.c) over
SDL_ttf. Xt 1.3.1, Xaw, Xpm, Xmu, Motif build from upstream source against
libX11-compat with small patch sets. Xt's event loop already blocks via
poll(Display->fd) (the event pipe). Xaw is covered transitively (Xt + Xpm + Xmu);
its widgets are exercised by Xfig, so Xaw-specific risk rides on TK5 (Xpm shape).

Derived from the WARN_UNIMPLEMENTED list in src/missing.c. Many are
by-design no-ops in a serverless, in-process-WM model; their warnings pollute any
replay missing-call gate.

### Requests accepted by design

These Xlib calls intentionally succeed without server-side effects in the
in-process display. They emit no unimplemented-call diagnostic.

| API | Behavior |
| --- | --- |
| `XSetScreenSaver`, `XActivateScreenSaver` | Return success. Screen saver settings and activation are managed by the host. |
| `XAddHost`, `XRemoveHost`, `XEnableAccessControl`, `XSetAccessControl` | Return success. The in-process display has no host access list. |
| `XKillClient` | Returns success. The display has no remote clients to disconnect. |
| `XFlushGC` | Returns immediately. GC changes are applied in-process. |
| `XSetIconSizes` | Returns success. The host window manager controls supported icon sizes. |
| `XChangeSaveSet`, `XAddToSaveSet`, `XRemoveFromSaveSet` | Return success. There is no X server connection whose teardown would reparent windows. |

Two capability queries also answer silently. `XGetScreenSaver` succeeds and
reports a disabled screen saver. `XExtendedMaxRequestSize` returns zero to
report that BIG-REQUESTS is unavailable.

### Keyboard mapping changes

The SDL keyboard and modifier mappings are fixed. `XSetModifierMapping`
returns the Xlib failure status `MappingFailed`. `XChangeKeyboardMapping`
and `XRebindKeysym` return `BadImplementation` directly as a shim-specific
failure status.
