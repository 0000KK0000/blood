# `tui`

Whole-cell integer retained-frame TUI toolkit (`tui`, `tui.kit`, and low-level `tui.engine`; `caps: [.Env]`, zero C sources, no dependency on `pkg/ui`). Built on `pkg/terminal`, `pkg/ui/tokens`, `pkg/ui/doc`, and `pkg/fuzzy`, reusing slab collections across frames with integer-only layout coordinates and direct `Copy` value types.

## Key files

- `color.blood`, `id.blood` — 4-byte packed `Color` and SplitMix64 hierarchical `Id` (`NO_ID`, `ROOT_ID`)
- `style.blood`, `theme.blood` — typed whole-cell `Sizing`, `Align`, `Justify`, `TextAlign`, `Anchor`, `Axis`, `Border`, `Insets`, `Style`, `Box`, `Scroll`, `Overlay`, leaf `*Options`, and pre-resolved non-`Copy` `Theme` (`InkPen`)
- `view.blood`, `leaves.blood` — declarative `View<Msg>` builder with `defer`-scoped trailing-brace containers (transparent unkeyed `box`, `row`, `col`, explicit `box_keyed`, `row_keyed`, `col_keyed`, `scroll`, `overlay`, `rich`, `keyed`, `indexed`, `with_theme`), flat labeled options with full domain field names (`width`, `height`, `foreground`, `background`, `padding`, `border_color`), linear `Group`/`IdScope`, `RichGroup`, and `()`-returning leaves (including `canvas` and `input_box`; read `v.last_id()` when needed)
- `runtime.blood` — headless and hosted `Runtime<Msg>`, getters/setters, and retained-frame query helpers
- `commands.blood` — `KeyChord` matching and command-palette fuzzy filtering
- `input.blood` — `ui.doc`-backed `TextInputState`, `TextInputOptions`, `text_input`, and `text_input_themed`
- `vlist.blood` — Fenwick-tree virtualized variable-height list (`VList`, `Seek`, `VisibleRange`)
- `harness.blood` — headless test driver (`TestApp<Msg>`) and layout/frame/focus audits
- `kit/` (`namespace tui.kit`) — reusable themed widgets:
  - `chrome.blood` — `KeyHint`, `TabItem`, `panel`, `card`, `status_bar`, `key_hints`, `tabs`
  - `dialog.blood` — `ConfirmOptions` (`modal` takes `tui.Overlay` directly), `modal`, `confirm_dialog`
  - `feedback.blood` — `ToastKind`, `SpinnerStyle`, `spinner_glyph`, `toast`
  - `table.blood` — `TableCol`, `TableSort`, `TableState`, width resolution, `table_header`, `table_row`, `table_cell`
- `engine/` (`namespace tui.engine`, plus `namespace tui` canvas helpers & `Runtime` host/settle methods):
  - `packed.blood`, `slab.blood` — 16-byte packed `TuiStyle`, SoA `Decl` (`aux_color`, `slot`, `pad_sides`), `Laid`, `NodeKind`, `RichSpan`, `Hit`, and slot tables
  - `metrics.blood`, `measure.blood`, `flex.blood`, `place.blood`, `hit.blood` — whole-cell integer layout and overlay-aware hit testing
  - `scratch.blood`, `text.blood`, `widgets.blood`, `raster.blood`, `surface.blood` — `terminal.Grid` rasterizer (allocation-free on warm frames with reused `PaintScratch`) and public canvas helpers
  - `focus.blood` — `FocusState`, traversal, collapsed-focus sync, and overlay focus traps
  - `host.blood` — terminal host open, flush state machine, rx decode, and resize/ground probes
  - `settle.blood` — focus/hover settlement, render loop, canvas layering, event routing, and `run`
- [`INTERFACE.md`](INTERFACE.md) — package interface contract
- `*_tests.blood` — package test suites

## Conventions & caveats

- **Box defaults & scoping** — `tui.Box` defaults to `width: .Hug, height: .Hug, align: .Stretch`; unkeyed `v.box`, `v.row`, and `v.col` pass the current `Id` scope through, while `v.keyed(key)` and `v.indexed(i)` push a descendant key scope without emitting a layout node.
- **Rich spans** — inside `v.rich`, an unset `v.span` foreground or background inherits the rich text's foreground and effective background, and span attributes are ORed into its base attributes; omit redundant matching colors on child spans.
- **Background clearing** — rasterization skips clearing a node's background when its own background is unset and its effective background matches the parent's, except for `Overlay`, `Input`, and low-color selected fills; an explicit non-default background forces a fill when the background is not already clean to erase overlapping siblings in a `Box` or unclipped overflowing `Row` or `Col`.
- **Hover styling** — `hover_background` defaults to `Color {}` and is resolved at build time on keyed `Box` containers when that node or a descendant is hovered; `to_scroll` and `to_overlay` drop it because `Scroll` and `Overlay` do not expose it.
- **Hover queries & backdrop clicks** — `v.scope_hovered()` returns `false` directly under `push_key`/`push_index` (including `v.keyed`/`v.indexed`) because those scopes emit no container node, even when an enclosing keyed container is hovered or a sibling shares the derived `Id`; use `v.is_hovered(v.child_id(key))` (includes descendants) or `v.is_hovered_exact(id)` (deepest named node only). `v.on_backdrop_click` is a no-op unless called inside an `Overlay` or immediately after closing one.
- **Custom event loops** — `rt.poll_host(mut h, wch, deadline, mut scratch)` appends reads to `rt.rx` with host-report provenance preserved (pass `scratch.len() >= terminal.HOST_MIN_READ_BUF` to avoid the 64-byte stack fallback); clear your reusable `Vec<terminal.Event>` and call `rt.step_bytes(b"", now_ns, mut events)` to compact consumed bytes and decode, honoring `rt.keys.wait_deadline(app_deadline)` (`0` = wait forever) including decoder expiry during non-input wakes.
- **Borrowed spans & message indices** — read `terminal.Event.Paste` and `terminal.Event.Unknown` spans out of `rt.rx` before the next decode (`step_bytes`/`step_host_bytes`) or `rt.compact_rx()`, since they point into `rt.rx`; resolve the `Option<u32>` returned by `rt.route_event(ev)` against `rt.view.msgs` before rebuilding the frame.
- **Cross-thread wakes** — open `terminal.WakeChannel.open()` on the UI thread, check `wch.is_open()`/`wch.status()` (`0` or `-errno`), and pass its copyable, generation-bound `wch.waker()` to workers. Enqueue messages before calling `waker.wake()` (wakes coalesce) and drain after waking; keep `terminal.HostSys`/`terminal.TermWakeCtlSys` on the UI thread (workers need only shareable `terminal.TermWakeSys`), close every handle including inactive failed opens via `terminal.WakeChannel.close(move wch)`, and note the wake pipe is single-owner per process and POSIX-only (`linux`, `macos`).
- **Repeatable draws & canvas encoding** — focus and hover settlement can rebuild the declaration up to `RENDER_PASSES` (4) times per frame, so keep `draw` repeatable. `rt.render` and `rt.render_with_canvas` clear and replace `rt.out` with the encoded delta before `rt.flush(mut h)`; to paint multiple candidates and encode only the final frame, call `rt.paint_with_canvas(now_ns, draw, after_paint)`, then `rt.commit()`, then `rt.flush(mut h)`, using `tui.paint_each_canvas(d, l, mut g) { slot, area, mut g => ... }` inside `after_paint`. Keep `tui.audit_frame`/`tui.audit_focus` off the normal render path.
- **Virtual list mutations & tail tracking** — `tui.VList.push`, `prepend`, and `set_height` return `false` without mutating on `i64` total-height overflow (and `set_height` also on an out-of-range row). Use `list.is_following_tail()` for user tail-follow intent and `vr.at_bottom` for viewport geometry, since they can differ (for example after `list.set_follow_tail(false, viewport_h)` while at the bottom).
- **Sanitizing & width policy** — `terminal.has_term_hazard(s)` scans without allocating, while `terminal.sanitize(s)` clones clean input (check `has_term_hazard` first to stay borrowed); use `terminal.push_sanitized(mut out, s, false)` for single-line output (newlines become spaces) or `terminal.sanitize_visible(s)` to show escapes visibly. In `ui.tokens.wrap_break(s, start, limit, max_cols)` (returning `LineBreak { end, next, cols }`), an oversized cluster takes its own line and `max_cols == 0` on non-empty input emits an empty line while advancing `next`; use `str_width_with`, `fit_with`, and `wrap_break_with` with `rt.caps.width_method` to match the terminal's width policy.
- **Lower-level `terminal.Screen`** — when using `pkg/terminal` directly, call `u.keys_from_host(h)` instead of `u.keys_from_start()` for bytes returned by `h.read`/`h.read_from` so synthetic resize/resume reports stay distinct from identical payload bytes (without either call, a later read ignores its `input`); with delayed decoding, call `h.sync_input_deadline(u.wait_deadline(0))` before reading again.

## Check & test

```sh
blood check pkg/tui/
blood test pkg/tui/
```
