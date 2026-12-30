# imgv improvements â€” implementation plan (handoff-ready)

Four user-requested improvements to the Phase 1 viewer in `D:\dev\imgv`, split into
self-contained task briefs that can be handed to separate subagents and run in parallel.

## Goals

1. **Cursor-anchored wheel zoom** â€” scrolling zooms in/out at the pointer; the image point under
   the cursor stays put.
2. **Flip** â€” flip the image horizontally and vertically (pixels, saved output, toolbar + keys).
3. **Save overwrites the opened file** â€” `S` / toolbar **Save** rewrites the current file in place
   (rotations/flips included); choosing a new file stays available as **Save As**.
4. **Rotate toolbar buttons as icons** â€” clockwise and counterclockwise circular-arrow icons
   instead of the `Rot CW` / `Rot CCW` text labels.

## Current state (verified 2026-12-30)

- `blood check` ok; 33 tests pass (`formats`, `viewer`, `transform`, `loader`, `folder`, `wic`).
- `transform.blood` has `rotate_rgba(w, h, src, Direction)` only (no flips).
- `viewer.blood` already has `zoom_by_at` / `zoom_to_at` (pivot around a stage-center-relative
  cursor); `app.blood` `stage_input` passes `ev.x/ev.y` to `Msg.Wheel`, and `handle_msg .Wheel`
  calls `zoom_by_at` with `cx = x - sw/2`, `cy = y - sh/2`. An off-center live check (fit 85%,
  two notches at stage-local `(200,150)`) reached 132% with the predicted image top-left
  `(-63,-84)` â€” i.e. the pivot already works; the task is to audit edge cases and lock it.
- `app.blood` `prompt_save` always opens the Save As dialog (`Msg.SaveDialog`, keys `s`/Ctrl+S,
  toolbar **Save**). `loader.blood` has `encode_for_path`, `save_file` (plain `Fs.write`).
- Toolbar rotate buttons are `v.button_styled("tb-rotcw", "Rot CW", ...)` and
  `v.button_styled("tb-rotccw", "Rot CCW", ...)`.
- `std.sys.Fs.write_atomic(path, bytes)` exists in this Blood (`std.sig`), and `ui.canvas` offers
  `Ctx.arc`, `Ctx.line`, `Ctx.tri_solid` for vector icons (`sf` `system_symbol` icons do not draw
  on Windows).

## Decisions and defaults (change here if the user objects)

| Topic | Decision |
|---|---|
| Flip keys | `H` = flip horizontal, `Shift+H` = flip vertical (same 4-binding case handling as `R`/`Shift+R`); paste stays `V` / Ctrl+V |
| Flip toolbar | Text buttons `Flip H` and `Flip V` next to the rotate icons |
| Quick save | `S`, `Ctrl+S`, toolbar `Save` â†’ overwrite current path atomically (`write_atomic`) |
| Save As | `Shift+S`, `Ctrl+Shift+S`; optional toolbar `Save As` button if the row fits in 1080 pt; dialog flow as today |
| Save fallback | Opened format not encodable (AVIF, HEIC, ICO, SVG) or pasted image (empty path) â†’ Save opens the Save As dialog with the suggested `.png` name |
| Save As result | On success the document becomes the saved target path (title/folder refreshed) |
| Quick-save failure | Toast with `SaveError.text`; original file untouched (atomic replace); `modified` stays true |
| JPEG quick save | Re-encodes with existing `encode_for_path` (JPEG quality 92, lossy) |
| Rotate icons | Canvas-drawn vector arrows in 32Ã—28 pt buttons matching toolbar height, hover/pressed bg via existing `btn` style, `v.describe_label` for accessibility |
| Wheel zoom | Keep the existing pivot math; fix only what the audit finds; add unit + live checks |

## Shared context for every subagent brief

- Repo: `D:\dev\imgv` (Blood package, root `package.blood`, entry `imgv.main`).
- Toolchain: prepend `C:\Users\Barsi\AppData\Local\Programs\Blood\bin` to `PATH` in each shell.
- Blood reminders: no `let mut` (locals are mutable); tests live in sibling `*_tests.blood` as
  `test "name" { ... }`; run `blood test <file>.blood --show-output`; keep `blood check` ok; avoid
  new `blood lint` warnings; copy string byte ranges with `imgv.slice_str` or `std.bytes.Bytes`,
  never `std.text.push_byte` on unvalidated bytes.
- **One writer per file.** Do not edit files outside your "Owns" list. If another file needs a
  change, report the exact needed change instead of editing it.
- Report back: files touched, what changed, commands run + results, open issues/assumptions.

## Task graph

```
batch 1 (parallel):  T1 transforms   T2 icons module   T3 save helper   T4 wheel audit
                                   \        |        /
batch 2 (main):      T5 integrate in app.blood (single writer), build, live verify
batch 3:             T6 fresh review subagent  â†’  main fixes + final check/test/build
```

| Task | Subagent | Owns (write) | Depends on |
|---|---|---|---|
| T1 Flip transforms | `general` | `transform.blood`, `transform_tests.blood` | â€” |
| T2 Icon buttons | `general` | `icons.blood` (+ `icons_tests.blood` if needed) | â€” |
| T3 Atomic overwrite save | `general` | `loader.blood`, `loader_tests.blood` | â€” |
| T4 Wheel zoom audit | `explore` | none (read-only) | â€” |
| T5 Integration + live verify | main session | `app.blood`, `main.blood`, `AGENTS.md`, `PLAN.md`, temp scripts | T1â€“T4 |
| T6 Review | `general` | none (read-only) | T5 |

---

## T1 â€” Flip transforms (subagent: `general`)

**Owns:** `transform.blood`, `transform_tests.blood`. **Do not edit** any other file.

Work:
1. In `transform.blood` add:
   - `@derive(Eq, Show, Copy) pub enum FlipAxis { Horizontal, Vertical }`
   - `pub fn flip_rgba(w32: u32, h32: u32, src: [u8], axis: FlipAxis) -> image.Image`
     - Horizontal = mirror leftâ†”right: destination `(x, y)` â† source `(w - 1 - x, y)`.
     - Vertical = mirror topâ†”bottom: destination `(x, y)` â† source `(x, h - 1 - y)`.
     - Dims unchanged; guard empty/undersized buffers and return an empty `image.Image` the same
       way `rotate_rgba` does.
2. In `transform_tests.blood` add tests using the existing `make_img`/`px_at`/`rot` helpers:
   - 2Ã—3 hand-checked mapping for horizontal and vertical.
   - Flip twice = identity (byte-for-byte) for odd and even dimensions.
   - Relations with rotation (corrected after T1 verification):
     `flip_h(rot_cw(img)) == rot_cw(flip_v(img))` and
     `rot_cw(flip_h(img)) == rot_ccw(flip_v(img))`; plus `rot 180 == flip_h + flip_v`.
     (The original brief's pairing `flip_h(rot_cw) == rot_ccw(flip_v)` was wrong.)
3. Run `blood test transform.blood --show-output`, `blood check`.

**Done when:** all transform tests pass (existing 3 + new flip tests), check ok, no edits outside
the two owned files.

---

## T2 â€” Canvas icon buttons module (subagent: `general`)

**Owns:** new `icons.blood` (and `icons_tests.blood` only if needed). **Do not edit** other files,
especially not `app.blood`.

Purpose: a reusable icon button for the toolbar that draws crisp vector arrow icons, because SF
Symbol icons (`system_symbol` / `IconKind.Symbol`) do not render on Windows.

API contract (exact names matter â€” `app.blood` will call these in T5):

```blood
namespace imgv

@derive(Eq, Show, Copy)
pub enum ToolIcon { RotateCw, RotateCcw, FlipHorizontal, FlipVertical }

/// Fixed-size (32 wide Ã— 28 tall pt) clickable toolbar icon button.
pub fn icon_button<Msg>(
    mut v: ui.View<Msg>,
    key: str,
    label: str,
    icon: ToolIcon,
    style: ui.StyleId,
    ink: ui.Color,
    move msg: Msg,
)
```

Implementation notes:
- Research first in `C:\Users\Barsi\AppData\Local\Temp\opencode\blood-src\pkg\ui`:
  `view.blood` (`View.canvas_static_styled`, `View.on_click`, `View.describe_label`),
  `canvas.blood` (`Ctx.arc`, `Ctx.line`, `Ctx.tri_solid`, `StrokeStyle`, `canvas.Pt`), and any
  tests using `canvas_static` to see working examples.
- Build it as: `v.canvas_static_styled(key, ui.Size { w: 32.0, h: 28.0 }, style, |mut ctx| { ... })`
  followed by `v.on_click(move msg)` and `v.describe_label(label)` (confirm the exact pattern
  from the UI source/examples). The caller's `style` carries bg / hover_bg / pressed_bg / border /
  radius; the canvas paints the arrow in `ink`.
- Icons: circular arrow (arc ~270Â° + filled arrowhead triangle at the arc end) rotating clockwise
  (for `RotateCw`) or counterclockwise (`RotateCcw`); simple flip symbols for `FlipHorizontal` /
  `FlipVertical` (e.g. opposing triangles + center bar). Keep strokes ~2 pt, anti-aliased by the
  canvas. Center inside the 32Ã—28 box with a ~9â€“10 pt radius.
- Avoid unused-code lint on the module (all four enum variants used in the match).
- Verify with `blood check` (the function will be unused until T5; that is fine for check, only
  `blood lint` may warn `unwired_export` until integrated). If feasible, add a headless smoke
  test that renders the view once via `ui.Window.headless`/`ui.Scene` (optional â€” live screenshot
  happens in T5).

**Done when:** `icons.blood` compiles with `blood check`, exports exactly the contract above,
reports any canvas API surprises (e.g. parameter order, `StrokeStyle` fields, `tri_solid` dx/flags
argument, whether `canvas_static_styled` + `on_click` is hit-testable and shows hover bg).

---

## T3 â€” Atomic overwrite save helper (subagent: `general`)

**Owns:** `loader.blood`, `loader_tests.blood`. **Do not edit** other files.

Work:
1. In `loader.blood` add:

```blood
/// Encodes `img` for `path`'s extension and atomically replaces `path` (temp file + rename).
pub fn save_file_overwrite(path: str, img: image.Image) -> Result<u64, SaveError> needs { std.sys.Fs }
```

- Implementation: `let bytes = encode_for_path(path, img)?`; `let n = bytes.len()`; call
  `std.sys.Fs.write_atomic(path, bytes)` (signature in `std.sig`:
  `fn std.sys.Fs.write_atomic(path: str, bytes: [u8]) needs { std.sys.Fs } fails { std.sys.IoError }`);
  map failure to `.Err(.Failed)`, success to `.Ok(n)`.
- Confirm from Blood docs/source/behavior that `write_atomic` replaces an existing destination
  file on Windows (check std docs via `blood guide std` or grep the std store; test empirically).
  If it does not overwrite, fall back to an explicit
  `std.os.temp_name`/temp file + `std.sys.Fs.rename` sequence that does, and say so in the report.
- Do not change `encode_for_path`, `encode_png`, or `save_file` signatures/behavior.

2. Tests in `loader_tests.blood` (use `testdata/tmp_*` paths and remove them at the end):
   - Write a 6Ã—4 PNG via `save_file`, then overwrite the same path with an 8Ã—5 image via
     `save_file_overwrite`; reload with `load_file` and assert new dims + pixel color; returned byte
     count equals written size.
   - Overwrite an existing `.jpg` with a different solid color; reload and assert dims + dominant
     channel changed.
   - Failure path: `save_file_overwrite("testdata/no_such_dir_xyz/out.png", img)` returns
     `.Err(.Failed)`.
3. Run `blood test loader.blood --show-output`, `blood check`.

**Done when:** all loader tests pass (existing 9 + new), check ok, no edits outside the two files.

---

## T4 â€” Wheel zoom-at-cursor audit (subagent: `explore`, read-only)

**Owns:** nothing â€” do not edit files.

Audit the full chain and report defects with file:line and a minimal proposed fix (no code
changes):
- `app.blood`: `stage_input` `.Wheel` â†’ `Msg.Wheel { x, y, dx, dy, precise }`; `handle_msg .Wheel`
  (computes `cx = x - sw * 0.5`, `cy = y - sh * 0.5`, calls `zoom_by_at`);
  `draw_image_positioned` (stage coordinate math, `sw = win_w`, `sh = stage_height(win_h)`).
- `viewer.blood`: `zoom_to_at`, `zoom_by_at`, `clamp_pan`, `pan_limit`, `on_resize`.
- `pkg/ui` source at `C:\Users\Barsi\AppData\Local\Temp\opencode\blood-src\pkg\ui`: confirm
  `InputEvent.x/y` for `InputKind.Wheel` are logical points relative to the handler node's rect
  (stage), including when the pointer is over overlays (`info-slot`, toast) or the image itself,
  and under a backing scale != 1.

Check specifically:
1. Pivot invariance from fit at several cursor points and notch counts (using
   `effect_zoom`, `pan_limit` numbers); expected top-left after N notches =
   `(sw - dw*z)/2 + ox`, `(sh - dh*z)/2 + oy`.
2. Zooming out at cursor until the image is smaller than the stage (clamps to centered) and then
   zooming back in at the same cursor â€” does the anchor still hold?
3. Edge clamping (`|ox| = pan_limit`) â€” expected unavoidable drift, confirm no jump.
4. After rotation/flip (dims swap or stay) and after window resize.
5. `wheel_factor(dy, precise)` sign/factor sanity: Windows wheel away (dy < 0) should zoom in;
   precise trackpad deltas should be smooth.

Also propose a concrete live verification recipe for T5 using the existing
`C:\Users\Barsi\AppData\Local\Temp\opencode\shot.ps1` (`-Keys "CLICK:x,y,wheel,120"` uses
window-rect-relative coordinates; content origin is about rect + (8, 39), stage top adds 44 pt)
and a pixel/correlation check for "image point under cursor is unchanged".

**Deliverable:** a concise findings report: confirmed facts, any bug + exact minimal fix, and the
verification recipe. If everything is correct, say so explicitly with the evidence.

---

## T5 â€” Integration, build, live verification (main session, single writer)

**Owns:** `app.blood`, `main.blood`, `AGENTS.md`, `PLAN.md`. **Depends on T1â€“T4.**

1. Verify each subagent output yourself (`blood test transform loader --show-output`,
   `blood check`, read `icons.blood`). Fix small issues in owned-by-subagent files only if needed
   and note it.
2. `app.blood` message changes:
   - Add `FlipHorizontal`, `FlipVertical`, `Save`; rename/keep `SaveAsDialog` (replaces
     `SaveDialog`).
   - `handle_msg`:
     - `.FlipHorizontal` / `.FlipVertical` â†’ `flip_in_state(mut s, .Horizontal | .Vertical)`:
       guard `has_image`; `flip_rgba(s.img_w, s.img_h, std.Vec.view_of(s.pixels), axis)`; replace
       `s.pixels`; `s.modified = true`; status `"Flipped horizontally"` / `"Flipped vertically"`;
       `s.need_replace = !s.image.is_none()`, `s.need_upload = s.image.is_none()`; view unchanged.
     - `.Save` â†’ `quick_save(mut s)`:
       - `!s.has_image` â†’ `s.status = "Nothing to save."`;
       - `s.path.is_empty()` or `!Format.can_encode(Format.from_path(s.path))` â†’
         `prompt_save(mut s)` (existing dialog fallback);
       - else `image.Image { w, h, pixels: s.pixels.clone() }` â†’ `save_file_overwrite(s.path, copy)`:
         `Ok(n)` â†’ `s.file_bytes = n; s.modified = false; s.status = "Saved ${base_name(s.path)} (${size_text(n)})"`;
         `Err(e)` â†’ `s.status = SaveError.text(e, s.path)`.
     - `.SaveAsDialog` â†’ existing `prompt_save`, updated on success to switch the document to the
       saved target: `s.path = target.clone()`, `s.title = title_for(s.path)`, `s.file_bytes = n`,
       `s.modified = false`, `s.folder = Folder.scan(s.path)`, status as today.
3. `bind_keys` (use a small local helper for the 4 case/shift combos to avoid repeating the
   R pattern):
   - `r`/`R` â†’ RotateCw, Shift variants â†’ RotateCcw (current behavior).
   - `h`/`H` plain â†’ `FlipHorizontal`; Shift variants â†’ `FlipVertical`.
   - `s` plain and Ctrl+S â†’ `Save` (quick save).
   - Shift+S variants and Ctrl+Shift+S variants â†’ `SaveAsDialog`.
   - Keep paste `v`/Ctrl+V, open `o`/Ctrl+O, copy `c`/Ctrl+C, `0` fit, `1` 100%, `+`/`=`, `-`,
     `F`/`F11`, arrows/Space/Backspace/Home/End/PageUp/PageDown, `I`, `Esc`.
   - Update `print_help` key list (`S` save, `Shift+S` save as, `H`/`Shift+H` flip H/V).
4. `draw_toolbar`:
   - Replace the two rotate text buttons with `icon_button(mut v, "tb-rotcw", "Rotate clockwise", .RotateCw, btn, theme.text, Msg.RotateCw)` and the CCW equivalent (32Ã—28 each).
   - Add `v.button_styled("tb-fliph", "Flip H", btn, Msg.FlipHorizontal)` and `"tb-flipv"`, `"Flip V"`.
   - `tb-save` â†’ `Msg.Save`; add `"Save As"` button (`Msg.SaveAsDialog`) only if the full row fits
     within 1080 pt without clipping (check the screenshot); otherwise skip the button and keep the
     shortcut.
5. Apply any T4 wheel fix (expected: none, or small).
6. `blood check`, `blood lint` (no new imgv warnings), `blood test` all seven imgv test files (formats, viewer, transform, loader, folder, wic, icons),
   `blood build imgv.main -o dist\imgv.exe`.
7. Live verification (screenshots via `shot.ps1`; keep the script's focus-click pattern, and use
   `WScript.Shell.AppActivate("title")` when keystrokes must reach a dialog):
   - **Wheel anchor**: fox AVIF at fit 85%, `CLICK:208,233,wheel,120` â†’ expect 132%, image top-left
     at stage `(-63,-84)` (features consistent with cursor-local zoom, not centered zoom); also
     zoom in at another corner and zoom out.
   - **Flips**: fox AVIF, keys `h` then `i` â†’ mirrored horizontally, dims 1204Ã—800, info says
     modified; fresh run with `+` variants or toolbar clicks for vertical; `h` twice returns the
     original framing.
   - **Quick save**: copy `sample.ico`-style PNG/JPEG test file to `testdata/tmp_qs.png` (create a
     colorful PNG via loader test or reuse an existing PNG), open it, `r`, `h`, `s` â†’ **no dialog
     appears**, toast `Saved tmp_qs.png (...)`; reload the file (app relaunch or `blood test`
     helper) and assert dims are swapped and pixel content is rotated+flipped. Also `sample.avif`
     + `s` â†’ Save As dialog opens (fallback), then cancel with Esc.
   - **Save As**: typing a new name in the dialog still saves; title switches to the new file.
   - **Rotate icons**: toolbar shows two circular-arrow glyphs (no `Rot CW`/`Rot CCW` text);
     clicking each (use `CLICK:x,y`) rotates CW / CCW; hover/pressed states visible.
   - **Regressions**: `Shift+R` still CCW, navigation, wheel, drag pan, paste `v`, copy `c`.
8. Clean up temp test files under `testdata/` (only the four committed samples remain).

**Done when:** all checks/tests pass, build ok, every live item above observed and reported.

---

## T6 â€” Fresh review (subagent: `general`, read-only)

**Owns:** nothing â€” do not edit files. Input: this plan + the T5 integration diff/state.

- Check each goal against the code and run `blood check` / `blood test` (all seven imgv test files) yourself.
- Look for: keybinding collisions (H/Shift+H vs caps lock, S/Ctrl+S vs Shift+S/Ctrl+Shift+S,
  paste V unaffected), wrong direction for CCW icon/behavior, quick-save fallback gaps (empty
  path, non-encodable format, read-only/failed write leaves `modified` true and original intact),
  Save As not updating folder/title, flip/rotate pixel math, toolbar overflow, zoom-at-cursor
  regression.
- Report blocking findings with file:line and a suggested fix; then non-blocking nits. Main fixes
  blockers and re-runs tests/build/live checks.

---

## Acceptance checklist (user-visible)

- [x] Scrolling zooms toward/away from the pointer position (verified off-center at two corners,
      from fit and from a zoomed/panned state).
- [x] Flip horizontal and flip vertical work from toolbar and keys; affect saved output.
- [x] Toolbar **Save** / `S` / Ctrl+S overwrites the opened file with edits (no dialog); works for
      PNG/JPEG/WebP/BMP/QOI/PPM/TGA/TIFF; non-encodable formats and pasted images fall back to
      Save As; Save As remains reachable (`Shift+S` / Ctrl+Shift+S, button if it fits).
- [x] Rotate toolbar buttons are clockwise / counterclockwise arrow icons; clicking them rotates
      the correct way.
- [x] `blood check` ok, `blood lint` no new imgv warnings, all tests pass, `dist\imgv.exe` builds
      and the live checks above pass.

---

## Outcome (2026-12-30)

Batch 1 (T1–T4) ran as parallel subagents; T5 integrated in the main session; T6 reviewed
independently. **T6 verdict: PASS, no blocking findings.** Final gates: `blood check` ok,
`blood lint` 0 imgv warnings, `blood test` 76/76 passed (48 imgv tests + 28 vendored windesk),
`blood build imgv.main -o dist\imgv.exe` ok.

Applied after review (T6 nits): relative fit-snap epsilon (`1e-5 * fit_scale`) in
`viewer.blood`, `s.format` refreshed after quick save, start-screen hint updated and centered,
icon-button docs note Enter (not Space) activation.

Implementation notes vs the brief:
- **T2**: `canvas_static*` nodes are `Spacer`s and paint no background, so `icon_button` is a
  styled zero-pad 32x28 `col` (`focus_for` set to its own id) wrapping a decorative
  `canvas_static` glyph, followed by `on_click` + `describe_label`. Public API matches contract.
- **T1**: the brief's identity `flip_h(rot_cw) == rot_ccw(flip_v)` was wrong; tests and this
  plan use `flip_h(rot_cw) == rot_cw(flip_v)` and `rot_cw(flip_h) == rot_ccw(flip_v)`.
- **T4**: wheel chain audited correct (no app change needed beyond the optional fit-flag snap).
- Known pre-existing limits not addressed here: toolbar clips below ~950 pt window width; a
  mislabeled `.jpg` holding PNG bytes quick-saves as JPEG (by extension); `.pgm/.pbm/.pnm`
  quick-save writes P6 PPM bytes under the old extension; app-level message glue (keys, quick
  save fallback, Save As switch) is live-verified only (no automated app tests).
---

## New task (2026-12-31): large-image memory (LOD for big JPEGs)

### Measured problem (testdata\big.jpg: 13800x2700 = 37.3 MP JPEG, 55 MB file)
- imgv now: peak WS 392 MB / private 560 MB, steady WS 249 MB / private 417 MB, GPU dedicated
  ~202 MB (baseline with sample.ico: 108 / 126 MB, GPU 44 MB).
- Windows Photos on the same file: 145 MB WS / 111 MB private.
- Cause: full-res RGBA8 CPU copy (149 MB) + full-res GPU texture (149 MB) + full JPEG decode
  temporaries; all kept resident even when viewing fit-to-window.

### Design
- For JPEG files over `LOD_TRIGGER_PIXELS` (16 MP), decode at load time with JPEG DCT scaling
  (`image.jpeg_decode_with(..., JpegOptions { scale: 1|2|4|8 })`, eighths) to the smallest scale
  whose dims cover the fit-to-window display in physical pixels (`fit_scale` x dpi scale). The
  decoded proxy ("LOD") is tiny (big.jpg at 1080x676: 1/8 -> 1725x338, 2.3 MB; at 2560x1396:
  1/4 -> 3450x675, 9.3 MB) and is the only thing kept in CPU (s.pixels) and GPU (s.image).
- `img_w/img_h` remain the full document dims (used by layout, fit, zoom, info). New `lod_w/lod_h`
  are the dims of s.pixels/texture (equal to img_w/img_h when not LOD). New `lod: bool`.
- Pending orientation relative to the file on disk is tracked as `Orient` (D4: R^rot after optional
  horizontal flip) and updated on every rotate/flip alongside the LOD pixels.
- Full resolution is materialized on demand from the file (`load_full_from_file`), transformed in
  one pass with `Orient`:
  - zoom/refine: when displayed physical pixels exceed LOD resolution
    (`img_w * zoom * scale > lod_w` or `img_h * zoom * scale > lod_h`) after zoom changes/resize;
  - copy to clipboard: materialize, encode PNG, then restore the LOD + previous orientation;
  - quick save / Save As: materialize (backup LOD + Orient), encode+write; on success reload the
    LOD from the saved file and clear orientation; on failure restore the backup (original file is
    untouched by `write_atomic`).
- Non-JPEG images and JPEGs <= 16 MP keep today's full-res behavior. Pasted images never LOD.

### Tasks
| Task | Subagent | Owns (write) | Depends on |
|---|---|---|---|
| T7 Orient algebra + single-pass dihedral transform | `general` | `transform.blood`, `transform_tests.blood` | - |
| T8 Scaled JPEG view loader + full-res reload | `general` | `loader.blood`, `loader_tests.blood` | - |
| T9 app.blood LOD integration + memory measurement | main session | `app.blood`, `PLAN.md` | T7, T8 |
| T10 fresh review (read-only) | `general` | none | T9 |

#### T7 contract (transform.blood)
- `@derive(Eq, Show, Copy) pub struct Orient { rot: u8 = 0u8, flip: bool = false }` = R^rot after
  optional H: `Orient.identity()`, `Orient.rot_cw`, `Orient.rot_ccw`, `Orient.flip_h`,
  `Orient.flip_v`, `Orient.dims(w, h) -> (u32, u32)`, `Orient.is_identity()`.
  Left-compose rules: rot_cw (a+1, b); rot_ccw (a+3, b); flip_h ((4-a)%4, !b); flip_v ((6-a)%4, !b).
- `pub fn transform_rgba(w32: u32, h32: u32, src: [u8], o: Orient) -> image.Image` - single-pass
  one-allocation transform, straight RGBA8, same guards as rotate_rgba.
- Tests: all 8 states equal sequential `flip_rgba(.Horizontal)` then `rotate_rgba(.Cw)` x rot;
  compose ops; dims; guards.

#### T8 contract (loader.blood)
- `pub const LOD_TRIGGER_PIXELS: u64 = 16_000_000u64`
- `Loaded` gains defaulted `full_w: u32 = 0u32`, `full_h: u32 = 0u32`, `lod: bool = false`.
- `pub fn jpeg_scaled_dims(w: u32, h: u32, scale: u32) -> (u32, u32)` = ceil(w*s/8), ceil(h*s/8).
- `pub fn set_lod_scale(w: u32, h: u32, target_w: u32, target_h: u32) -> u32` smallest of
  [1,2,4,8] covering target, else 8.
- `pub fn load_file_for_view(path: str, stage_w: f32, stage_h: f32, dpi_scale: f32) -> Result<Loaded, LoadError> needs { std.sys.Fs, Wic }`:
  JPEG over threshold -> `image.inspect` for dims, fit target via `fit_scale`, pick scale, scaled
  decode (`JpegOptions { scale, conversion: .Pillow }`) -> `lod: true, full_w, full_h`; else full
  `decode_image`.
- `pub fn load_full_from_file(path: str) -> Result<image.Image, LoadError> needs { std.sys.Fs, Wic }`:
  full decode (no LOD).
- Keep `load_file`/`load_bytes` behavior; load_file fills full_w/full_h, lod=false.

#### T9 acceptance
- `blood check`, `blood lint` (0 imgv warnings), `blood test` all pass, build ok.
- Memory on testdata\big.jpg at 1080x720: steady WS <= ~140 MB (target ~115 MB), peak WS <= ~200 MB,
  GPU dedicated <= ~60 MB; Photos was 145 MB WS / 111 MB private.
- big.jpg fit view sharp (LOD covers fit); zoom to 100% refines to full-res sharp; rotate/flip on
  LOD is instant and correct; quick save / Save As / copy produce full-res transformed output;
  save failure keeps original + restores LOD; navigation/other formats/flip/rotate tests unchanged.

### LOD task outcome (2026-12-31)

- T7, T8 ran as parallel subagents (disjoint files); T9 integrated in `app.blood`; T10 reviewed.
- Measured on `testdata\big.jpg` (13800x2700, 55 MB) at the default 1080x720 window:
  - Before: peak WS 392 MB / private 560 MB, steady WS 249 MB / private 417 MB, GPU dedicated 202 MB.
  - After: peak WS 114 MB / private 136 MB, steady WS 114 MB / private 136 MB, GPU dedicated 47 MB
    (baseline with sample.ico: 108 / 126 MB, GPU 44 MB; Windows Photos: 145 MB WS / 111 MB private).
  - At load the viewer holds the 1/8-scale proxy 1725x338 (2.3 MB) for big.jpg.
- Verified live: fit 8% sharp preview; `1` (100%) refines to full-res sharp; fullscreen 2560x1440
  upgrades the proxy to 1/4 (3450x675) and stays low-memory; rotate/flip transform the proxy
  instantly and track `Orient`; 30% zoom uses the 1/2 proxy and `0` (fit) shrinks back; quick save
  after rotate+flip rewrites the JPEG at 2700x13800 (9.1 MB) in ~1.7 s and returns to the proxy
  (117 MB WS); copy materializes full-res PNG to the clipboard and restores the proxy (112 MB WS);
  a locked/unreadable source file shows an error, keeps the original untouched and stays on the
  proxy (116 MB WS); 12.1 MP JPEG ("1 copy.jpg") and other formats keep the full-res path.
- Note: after refining to full resolution (100% on a huge JPEG), the full buffer stays resident
  until another image is opened or (after a save) the proxy is reloaded; non-JPEG large images
  still decode full-res (only JPEG has DCT scaled decode here).

### T10 review + fixes (2026-12-31)

T10 found 3 blocking issues; all fixed in `app.blood` and re-verified live:

- **B1** rotated-zoom scale selection: `maybe_refine` passed the transformed document dims as the
  stage; fixed to pass file-orientation dims (`Orient.dims(orient, img_w, img_h)`), with a pure
  `refine_target_scale` pre-check so the file is not re-read when the level would not change.
  Verified: big.jpg rotated + `1` (100%) now refines to full res (GPU 194 MB, info "100% Â· modified");
  rotated at ~19% uses the covering 1/4 proxy (GPU 55 MB, sharp).
- **B2** save at zoom > fit dropped to the fit proxy: after a save, `adopt_saved_view` now picks the
  detail level for the current zoom and `maybe_refine` runs after it. Verified: quick save at 30%
  keeps the 1/2 proxy (GPU 82 MB) and a sharp 30% view; saved file 13800x2700.
- **B3** full resolution never demoted: `orient` is now kept as the pending transform relative to
  the file on disk for full-res documents too (composed on rotate/flip whenever `path` is set,
  kept by `materialize_full` and full adoption, reset only after a successful save). `maybe_refine`
  now runs for full-res documents as well and demotes to a JPEG proxy when the display fits within
  40% of full dims (hysteresis margin around the 50% full/half boundary). `std.mem.trim_heap()`
  (HeapCompact on Windows) is called whenever a large buffer is dropped (demotion, post-save
  adopt, copy/failed-save restore). Verified on big.jpg: fresh 114 MB WS / 135 MB priv / 47 MB GPU
  -> `1` 394 / 562 / 194 -> `0` (after trim settles) **119 MB WS / 139 MB priv / 48 MB GPU**.
- Nits applied: failure toast in Save As now names the source file; maybe_refine doc comment states
  that full res loads once the display exceeds the half-scale proxy (~50% physical for big.jpg).

Final gates: `blood check` ok, `blood lint` 0 imgv warnings, `blood test` all pass,
`blood build imgv.main -o dist\imgv.exe` ok.



---

## Task (2026-12-31): footer status bar

A small single-file UI change in `app.blood` (~60 lines). No new module, struct, test file or
parallel subagent split - one file has no independent seams to hand off; splitting would only add
overhead. One quick read-only review pass after implementation, then live verification.

### What
- Footer bar at the bottom of the window (below the stage), 32 pt tall, same surface/border look
  as the toolbar, always visible.
- **Left**, in this order: file name, file size, file dimensions.
- **Middle** (centered in the window): opened-file position `x / x` (moved out of the toolbar).
- **Right**: `[-] zoom% [+]` zoom controls (moved out of the toolbar; Fit and 1:1 stay there).

### How (`app.blood` only)
1. `pub const FOOTER_H: f32 = 32.0`; `stage_height(win_h)` subtracts `TOOLBAR_H + FOOTER_H`
   (clamped at 0). Every stage consumer already goes through `stage_height`, so fit, zoom-at-cursor,
   pan, LOD refine and drawing inherit the 32 pt shorter stage. Update the stale comment on State.
2. `priv fn draw_footer(s: State, theme: ui.Theme, mut v: ui.View<Msg>)`:
   - `v.stack("footer", ui.Box { style: footer_style, w: .Fill, h: .Fixed { pt: FOOTER_H } })`
     with three full-width rows (`w: .Fill, h: .Fill, align: .Center`) overlapping:
     - `ft-left`: Row justify Start, gap 12, pad left 12: `v.text("ft-name", name, name_st)`,
       `v.text("ft-size", size, dim_st)`, `v.text("ft-dims", dims, dim_st)`.
     - `ft-mid`: Row justify Center: `v.text("ft-pos", s.folder.position_text(), dim_st)`.
     - `ft-right`: Row justify End, gap 6, pad right 10:
       `v.button_styled("ft-zout", "-", ft_btn, Msg.ZoomOut)`,
       `v.text("ft-zoom", zoom_label(s), zoom_st)`,
       `v.button_styled("ft-zin", "+", ft_btn, Msg.ZoomIn)`.
   - Labels inline from existing state/helpers (no new struct):
     - name: `s.path.is_empty()` -> `if s.has_image { "clipboard.png" } else { "No image" }`, else `base_name(s.path)`
     - size: `if s.has_image { size_text(s.file_bytes) } else { "—" }`
     - dims: `if s.has_image { "${s.img_w} × ${s.img_h} px" } else { "—" }`
     - middle: `s.folder.position_text()` (`2 / 6`, or `0 / 0` for pasted/no folder)
     - zoom: existing `zoom_label(s)` (`-` when no image)
   - Styles: `footer_style = Style { bg: .Some(theme.surface), border: .Some(theme.border), border_w: 1.0 }`;
     `ft_btn` compact (bg surface, hover_bg border, pressed_bg accent, border, border_w 1,
     radius 6, color text, pad xy(8, 3), font 12 medium); `name_st` text 12.5 medium,
     `dim_st` muted 12 regular, `zoom_st` text 12 semibold.
   - No filename truncation helper: long names simply show in full (at very narrow windows the
     left block can approach the centered counter - accepted).
3. `draw` root column: toolbar, stage, `draw_footer(s, theme, mut v)`.
4. Toolbar: remove `tb-pos`, `tb-zout`, `tb-zoom`, `tb-zin` and the now-unused `dim`/`bold` styles
   from `draw_toolbar`. Keep: Open Prev Next | Fit 1:1 | rotate icons, Flip H, Flip V | grow |
   Copy Paste Save Save As Info.

### Verify
- Gates: `blood check` ok, `blood lint` no imgv warnings, `blood test` 88/88, build `dist\imgv.exe`.
- Live (1080x720; stage is now 644 pt tall):
  - fox AVIF: footer left shows `fox.profile0.8bpc.yuv420.avif` then `78.9 KB` then `1204 × 800 px`;
    middle `3 / 6` centered; right `- 81% +`; toolbar has no position/zoom controls; fit 81%
    (image 969x644 centered in the stage).
  - Click footer `-` then `+`: zoom 65% then 81%, label follows; toolbar Fit / 1:1 still work.
  - Right arrow: footer name/size/dims and counter update (hato `4 / 6`, `3082 × 2048 px`).
  - big.jpg: `big.jpg` / `52.4 MB` / `13800 × 2700 px` / `2 / 6`; off-center wheel zoom still
    anchors at the cursor with the new stage height; `1` then `0` LOD demotion unchanged.
  - Empty state: `No image`, `—`, `—`, `0 / 0`, `-`. Pasted: `clipboard.png`, size, dims, `0 / 0`.
    Missing file: its basename, `—`, `—`, folder position.
  - Fullscreen `F`: footer spans 2560, counter centered at 1280, zoom group at the right edge.
  - Rotate/flip/save/copy/Info regressions; `testdata/` clean.

### Out of scope (YAGNI)
New module / `FooterText` struct, subagent split, filename ellipsis truncation, footer visibility
toggle, dedicated test file (visual layout + existing gates are the check).

### Footer outcome (2026-12-31)

Implemented as planned in `app.blood` only (~75 lines): `FOOTER_H = 32.0`, `stage_height` subtracts
`TOOLBAR_H + FOOTER_H`, `draw_footer` (footer stack with `ft-left` / `ft-mid` / `ft-right` rows),
toolbar position/zoom controls removed.

Verified live (1080x720, `testdata/` 6 files): fox AVIF footer `fox.profile0.8bpc.yuv420.avif` /
`78.9 KB` / `1204 × 800 px` | `3 / 6` centered | `- 81% +`; stage 644 pt tall, fit 81%; footer
`-` click -> 64%, `+` click -> 101%; Right arrow -> hato `253.0 KB` / `3082 × 2048 px` / `4 / 6` /
31%; big.jpg `big.jpg` / `52.4 MB` / `13800 × 2700 px` / `2 / 6` / 8% and off-center wheel zoom
still anchors horizontally (cursor image px 3833.3 before and after; vertical clamps to centered
while the image is shorter than the stage); empty `No image  —  —  |  0 / 0  |  -  -  +`;
missing file `no_such_image_xyz.png  —  —  |  5 / 7`; pasted `clipboard.png  1.0 KB  64 × 64 px  |
0 / 0  |  - 100% +`; 50-char filename fits without overlap at 1080 (left ends ~478, counter 540);
fullscreen 2560x1440 footer left edge / centered `3 / 6` / right `- 100% +`.
Gates: `blood check` ok, `blood lint` 0 imgv warnings, `blood test` 88/88 fresh, build ok,
`testdata/` back to its 6 files.

---

## Task (2026-12-30): async detail refinement for large JPEGs (zoom without decode stalls)

### Problem (measured on testdata/big.jpg, 13800x2700, 1080x720)
- `maybe_refine` ran in `handle_msg` on every view change and called `load_file_for_view`
  synchronously: whole-file read (~9 ms) + JPEG decode at the target DCT scale (1/8 289 ms,
  1/4 339 ms, 1/2 486 ms, full 1065 ms). Wheel zoom stalled the UI thread at each level crossing:
  325 / 498 / 1061 ms going in, 495 / 341 / 277 ms going out. Fast in/out oscillation across the
  40-50% hysteresis band (full <-> 1/2) froze the UI 3092 ms of a 3803 ms window (~1.55 s per
  cycle); fast spins also merged wheel input (16 notches -> 37% instead of 278%).
- The default viewer here (Microsoft.Windows.Photos 2608.1401.21.0 "Photo Viewer") uses two quality
  tiers (Preview, Full) rendered by Direct2D/D3D11 with asynchronous WIC/D2D loads: zoom is only a
  GPU transform of the bitmap already shown; the sharp image appears when the background decode
  lands. imgv already has the preview tier (LOD proxy); the missing piece was doing the decode off
  the UI thread and only when the user pauses.

### Change
- `refine.blood` (+ `refine_tests.blood`): `RefineReq { path, scale, orient, gen }`,
  `RefineRes { pixels, base_w, base_h, w, h, lod, scale, gen, ok }`, `decode_refine` (read +
  `image.inspect` + `image.jpeg_decode_with` at scale + `transform_rgba(orient)`; never traps) and
  `refine_worker(req_ch, res_ch)` (recv until closed, decode, send; pure CPU + `std.sys.Fs`).
- `app.blood`:
  - State: `view_gen` (bumped by `note_view` on every zoom/resize/fit/actual/dblclick/wheel change),
    `doc_gen` (bumped by `touch_doc` whenever pixels/orient/document identity change outside the
    async adoption: load, paste, error, rotate, flip, save/adopt/restore/materialize), `refine_view`
    + `refine_want` + `refine_deadline_ns` (debounce budget for the current view, 0 = idle/blocked),
    `refine_busy`.
  - `maybe_refine` replaced by pure `refine_want_scale(s)` (same LOD thresholds/hysteresis/target
    selection) and `refine_result_fits(s, res)` (dimension/base/pixel-count validation).
  - Zoom/view handlers only update state + `note_view` (never decode). `Msg.RefineTick` is a no-op
    timer wake. `shell()` declares `sh.every("refine-poll", 16 ms)` while `refine_busy`, else
    `sh.at("refine-due", deadline)` while a debounce is armed; omitted declarations prune the timer.
  - `pump_refine` runs in the Runner loop body between turns (before `drain_gpu`): drains finished
    results, adopts one only if `res.gen == doc_gen`, `res.scale == refine_want_scale(s)` and it
    fits (else drops it; failure sets the "Couldn't load detail" status and does not retry until the
    view changes), then runs the debounce state machine (`REFINE_DEBOUNCE_NS = 120 ms`; a request is
    sent only after the view has been idle for the whole debounce; at most one job in flight).
  - `run_app` (needs `std.tasks.Tasks`): `req_ch` (cap 1) / `res_ch` (cap 4); `scope { fork
    refine_worker; loop { r.next; pump_refine; drain_gpu }; close(req_ch); join; release }`.
  - `main.blood` provides `std.tasks.Tasks = std.tasks.PoolTasks`.
  - Save/copy keep their synchronous full-res materialization (explicit commands); `touch_doc`
    invalidates any in-flight result so it is dropped.
- `PLAN.md`: this section.

### Verified
- Gates: `blood check` ok, `blood test` 93/93 (88 + 5 new refine tests), `blood lint` 0 imgv
  findings, `blood build imgv.main -o dist\imgv.exe --release` ok.
- Live (release exe, big.jpg, 1080x720; SendMessageTimeout(WM_NULL) stall monitor):
  - 12 wheel notches in, 400 ms apart: UI-thread busy 30 ms of 5.49 s (was 1936 ms; the 30 ms blip
    is the full-res texture replace); 12 notches out: 0 ms (was 1148 ms).
  - Fast oscillation 6 down + 6 up (45 ms apart) x2 at ~73%: 0 ms busy of 3.69 s (was 3092 ms of
    3.80 s).
  - 14-notch 30 ms wheel spin: 178% (all notches applied), full res adopted after settling.
  - `1` at 100%: settles to full res (GPU dedicated 194 MB, Info "100% · original", no "preview");
    `0`: back to 1/8 proxy (GPU 48 MB, WS 120 MB after ~8.5 s, Info "8% · original · preview").
  - Quick `1` then `0` at 260 ms: in-flight full result dropped, stays at proxy (114 MB WS / 47 MB
    GPU). `1` -> `0` -> zoom to 15%: stale full dropped, 1/4 proxy adopted (GPU 55 MB).
  - Next during in-flight job (big -> fox): OK. Rotate during in-flight full job: ends at rotated
    full res (2700x13800, "100% · modified", GPU 194 MB); fit after rotate demotes to 1/4 (48 MB).
  - Quick save on a copy at 30% (1/2 proxy): file rewritten in 1.3 s, returns to the 1/2 proxy
    (82 MB GPU, Info "30% · original · preview"); save while a full job is in flight works and
    memory settles (120 MB WS / 141 MB priv / 48 MB GPU after fit).
  - Deleted file then zoom in: error status, proxy stays, 0 ms CPU idle, no auto-retry when the
    file returns, retries after the next view change and adopts full res.
  - Idle CPU after settle: 0 ms over 3 s (timers pruned). ESC during in-flight full decode exits
    after ~0.87 s (worker join waits for the current decode).
  - `testdata/` back to its 6 files; temp scripts under `%TEMP%\opencode` only.
- Behavior notes: full-resolution refine now decodes via `image.jpeg_decode_with` only (no
  `decode_image`/WIC fallback for corrupt/mislabeled `.jpg`; proxy path never had it); exiting the app
  during an in-flight decode waits for that decode to finish (<= ~1.1 s); wheel-factor magnitude
  merging on fast spins observed before is gone now that the UI thread no longer stalls mid-spin; a
  running decode cannot be cancelled, so a newer request waits for the stale one to finish (its
  result is dropped, then the new level loads after the debounce); rotate/flip/copy/save bump
  `doc_gen` and can discard a nearly finished decode and re-request it; after a failed detail load
  the toast stays until replaced/cleared (no retry until the view changes).

### Review (fresh read-only subagent)
- Verdict: no blocking findings (state machine, timer wiring, channel/scope lifecycle and LOD
  policy equivalence all checked; `refine_want_scale` thresholds confirmed identical to the old
  `maybe_refine`; scratch probes confirmed scale-8 decode byte-identical to `load_full_from_file`,
  rotated scale-8/scale-4 output, threshold boundaries, 34-zoom settle grid with no re-request
  loop, and `refine_result_fits` accept/reject cases).
- Applied nits: `decode_refine` rejects files > `MAX_FILE_BYTES` after read; added a scale-8
  full-resolution + rotated test on `testdata/1 copy.jpg`; field comments on the refine state;
  comment typo fix.
- Left as-is: `Task.join` result at exit is ignored (the worker is written not to trap; a trap
  would leave the poll timer running), `try_send` failure arm is unreachable with `req_ch` cap 1
  and one in-flight job, 16 ms poll redraws during a decode (measured cheap), the pre-existing
  unreachable exit-code-2 path on window-open failure.

---

## Task (2026-12-30): color-managed CMYK JPEG preview (match Windows Photos)

### Problem (measured)
- User report: imgv's preview of `testdata/big.jpg` shows noticeably different shades of blue and
  pink than Windows Photos (screenshots of both attached).
- Root cause: `big.jpg` is a 13800x2700 **4-component Adobe CMYK JPEG** (APP14 transform 0) with an
  embedded 557 KB **U.S. Web Coated (SWOP) v2** press ICC profile. `pkg/image`'s JPEG decoder
  (`jpeg/render/ycc_rows.blood`, `render_generic_dst`) converts CMYK with a naive multiply
  `(255-C)*(255-K)/255` and ignores the profile: e.g. source pixel (220,70) of the SWOP swatch
  decodes to saturated blue (7,78,253) instead of (8,91,169); (7350,640) -> (233,23,255) instead of
  (219,56,148).
- Windows Photos is color-managed: WIC exposes the frame as native `32bppCMYK`, and the embedded
  profile is transformed to sRGB (WIC `IWICColorTransform` / lcms perceptual). Measured against a
  real Windows Photos capture at fit: WIC color-managed MAE **1.90** (floor ~1.9; Photos capture vs
  lcms ICC reference 3.19 when both downsampled), naive multiply MAE **6.78** (3.19 floor).
- WIC's JPEG codec also supports DCT-scaled CMYK decode through `IWICBitmapSourceTransform`
  (`GetClosestSize` returns exactly `ceil(w*s/8)` = `jpeg_scaled_dims` for 1/8..1/2, verified on
  odd dimensions), so the LOD proxy path keeps its memory footprint.

### Change
- `win/wic.c`: `imgv_wic_decode_cmyk(data, data_len, target_w, target_h, rgba, rgba_len, out_w,
  out_h)` + `imgv_wic_cmyk_info`: decode frame as 32bppCMYK (full, or DCT-scaled CMYK via
  `IWICBitmapSourceTransform` + `CreateBitmapFromMemory`), extract embedded APP2 `ICC_PROFILE`
  chunks, convert through `IWICColorTransform` (source profile only when its header colour space is
  "CMYK", destination system `sRGB Color Space Profile.icm`) into the caller's buffer, fall back to
  `IWICFormatConverter` when no usable profile, swizzle BGRA->RGBA in place. Same return codes as
  `imgv_wic_decode` (two-call size pattern).
- `wic.blood`: `pub shareable extern service Wic` (the refine worker calls it; every C call is
  stateless with its own WIC objects and COM init), new `cmyk_info`/`decode_cmyk` bindings and
  `pub fn wic_decode_cmyk(data, target_w, target_h) -> Result<image.Image, WicError>`.
- `loader.blood`: `pub fn jpeg_is_cmyk(data)` (first SOF marker has 4 components: CMYK or YCCK),
  `pub fn decode_jpeg_scaled_native(data, scale)`; `decode_image` routes 4-component JPEGs through
  `wic_decode_cmyk(data, 0, 0)` (native fallback on any error); `load_file_for_view` LOD branch
  routes CMYK proxies through `wic_decode_cmyk(data, expect_w, expect_h)` and accepts only when the
  dims equal `jpeg_scaled_dims(w, h, scale)` (else native fallback). RGB/gray JPEG and all other
  formats are untouched.
- `refine.blood`: `decode_refine`/`refine_worker` need `Wic`; CMYK JPEGs decode through
  `wic_decode_cmyk` (full at scale 8, proxy dims otherwise), same dims check + native fallback.
  This covers zoom refinement and `load_full_from_file`, so 100% view, copy and quick save use the
  color-managed pixels too (a rotated quick-save of big.jpg rewrites a 2700x13800 sRGB JPEG whose
  colors match the ICC reference at MAE ~1.1).
- `testdata/cmyk_swop.jpg`: new 400x280 CMYK JPEG fixture (crop of big.jpg re-encoded with the same
  SWOP profile, 300 DPI, 714 KB) for fast deterministic color tests.
- Tests: `loader_tests.blood` (`jpeg_is_cmyk` header cases; fixture full decode via `load_file` and
  `load_bytes` color values; big.jpg fit proxy color values) and `refine_tests.blood` (proxy color
  check, `imgv.Wic` provided in decode_refine/worker tests).

### Verified
- Gates: `blood check` ok, `blood test` 111/111 passed, `blood lint` 0 imgv findings, `blood build
  imgv.main -o dist\imgv.exe` ok.
- Live (fixed `imgv-dev.exe`, 1200x800): big.jpg fit renders the fit proxy with color-managed
  colors — box-downsampled comparison vs the Windows Photos capture: imgv MAE **3.70** (Photos
  capture vs ICC reference floor 3.19); old naive rendering 6.21. `1` (100%) adopts the full-res
  color-managed refine (white stays white, green logo yellow-green, paddle/handle pinks match
  Photos). Rotate + quick-save of a big.jpg copy rewrote an 8.3 MB 2700x13800 RGB JPEG (toast
  `Saved big_save.jpg (8.3 MB)`, footer inches reset to 96 DPI) that matches the rotated ICC
  reference at MAE 1.07.
- Memory/time on big.jpg (1080x720 fit): load WS 117 MB / private 138 MB (LOD baseline 114/136),
  `1` -> WS 398 / private 565 (same as the pre-existing full-res refine), `0` demotes back to
  WS 123 / private 142. CPU 0.44 s load, +0.67 s full-res refine.
- Fallback checked via probes: CMYK JPEG without ICC uses WIC's built-in CMYK conversion; a
  non-CMYK frame returns Unsupported and the callers fall back to the native decoder; profile color
  space must be "CMYK" before `IWICColorTransform` is used.

### Notes / out of scope
- Scope is 4-component (CMYK/YCCK) JPEGs. Color management for RGB images carrying non-sRGB ICC
  profiles (e.g. Display P3 / Adobe RGB JPEG/PNG/TIFF) is not changed; such images still render
  through the native decoders without profile conversion. EXIF orientation is unchanged.
- A brief detour restyling the app chrome (Photos-like UI) was reverted at the user's
  clarification; the concurrent DPI/physical-size work (`metadata.blood`, loader/app changes) was
  preserved.

### Review (fresh read-only subagent)
- Verdict: **no blocking issues**. C code checked by reading plus a scratch harness (3 000+
  decodes, concurrent threads, odd dims/no-ICC/invalid inputs; `clang -Wall -Wextra -Wpedantic`
  clean, no leaks), `Wic` shareable safety confirmed, routing/fallbacks match the LOD/refine
  contracts (WIC `GetClosestSize` == `jpeg_scaled_dims` on 12/12 odd-size cases; YCCK routed and
  converted by WIC; timings equal or faster than native: 1/8 313 ms, full 703 ms vs 289/1065 ms).
- Non-blocking findings applied: `wic.blood` now rejects a second-call size that differs from the
  probe dims in both wrappers; `wic.c` frees the CMYK staging buffer right after
  `CreateBitmapFromMemory`, maps non-OOM creation failures to `DECODE_ERROR`, drops a dead
  assignment; added tests for CMYK `decode_refine` at scale 8 (`cmyk_swop.jpg`), an
  ICC-vs-fallback-distinguishing swatch `(9,0)` in the fixture test, and the no-ICC fallback
  (`IWICFormatConverter`, stripped APP2 chunks → `(53,80,143)` at the blue swatch).
- Left as-is (optional): inconsistent multi-profile ICC chunk metadata simply fails the profile
  init and falls back to WIC's generic conversion.
- Final gates after review fixes: `blood check` ok, `blood test` **113/113** passed, `blood lint`
  0 imgv findings, `blood build imgv.main -o dist\imgv.exe` ok; rebuilt `dist\imgv.exe` live-checked
  on big.jpg (fit capture vs Photos: MAE 3.70, old 6.21; 100% full-res refine color-managed).

---

## Task (2026-12-30): footer file type, color type and physical size

User requests: show the image color type and file type in the footer, plus the physical size in
inches (`pixels / DPI`).

- `metadata.blood` (+ `metadata_tests.blood`, 25 tests): `Dpi`/`read_dpi`/`size_inches` for print
  resolution (PNG pHYs, JPEG EXIF/JFIF, TIFF, BMP, WebP EXIF; 96 DPI per-axis fallback), and
  `ColorType { Gray, GrayAlpha, Rgb, Rgba, Indexed, Cmyk, Vector, Unknown }`, `ColorType.name()`,
  `read_color_type(data, format)`: PNG IHDR (+ tRNS promotion), JPEG/WebP/QOI/BMP/GIF probes, TGA
  header, TIFF photometric tag 262, ICO directory + embedded PNG/DIB, AVIF/HEIC
  `meta -> iprp -> ipco` `pixi`/`auxC`, SVG -> Vector. Pure, bounds-checked, `.Unknown` on
  garbage; existing `read_dpi` unchanged.
- `loader.blood`: `Loaded.dpi` and `Loaded.color`; `SavedFile { bytes, color }` returned by
  `save_file` / `save_file_overwrite` (color read from the encoded bytes, so PNG reports RGB or
  RGBA as written and JPEG reports RGB/CMYK as written).
- `app.blood`: `State.dpi` (swaps axes on quarter turns, resets to 96 DPI after saves) and
  `State.color` (follows load/paste, resets on error, takes the encoded color after every save).
  Footer left: `name | file type | color type | size | dims | inches`.
- Verified: `blood check` ok, `blood test` 126/126, `blood lint` 0 root findings, `dist\imgv.exe`
  built. Live footer (1080x720): big.jpg `JPEG CMYK 52.4 MB 13800 × 2700 px 46.0 × 9.0 in`,
  1 copy.jpg `JPEG RGB 3.7 MB 2400 × 5044 px 2.0 × 4.2 in`, cmyk_swop.jpg `JPEG CMYK 697.8 KB
  400 × 280 px 1.3 × 0.9 in`, fox.avif `AVIF RGB 78.9 KB 1204 × 800 px 12.5 × 8.3 in`, hato.avif
  `AVIF RGB 253.0 KB 3082 × 2048 px 32.1 × 21.3 in`, sample.heic `HEIC RGB 2.1 MB 3213 × 5712 px
  33.5 × 59.5 in`, sample.ico `ICO RGBA 45.2 KB 64 × 64 px 0.7 × 0.7 in`.

---

## Task (2026-12-30): view oversized images via a WIC-scaled display proxy

Problem: `LOGO CAFE copy3.png` (28800×9976 = 287.3 MP RGBA PNG, 8.8 MB) showed
"Can't open ...: the image is too large to display." Native PNG decode is full-resolution only; the
image package caps one RGBA raster and the PNG inflated stream at 256 MiB (64 MP), imgv's loader and
WIC decode cap at 64 MP, and the renderer's single texture is capped at 16384 px per axis. On copy3
one RGBA raster would be 1.07 GiB and the inflated PNG stream 1.15 GB.

Change:
- `win/wic.c`: `imgv_wic_info` now reports dims for any decodable frame (probe before the pixel
  cap); `imgv_wic_decode` with a real buffer still enforces `IMGV_WIC_MAX_PIXELS`. New
  `imgv_wic_decode_scaled` streams the frame through `IWICBitmapScaler` (Fant) +
  `IWICFormatConverter` (32bppBGRA) directly into the caller's buffer, in-place BGRA→RGBA swizzle,
  no full-resolution raster or staging malloc. Probe: copy3 4096×1419 in 1.2 s at 42 MB peak WS.
- `wic.blood`: `Wic.decode_scaled` extern, `WicSize`, `wic_probe(data)`, `wic_decode_scaled(data, tw, th)`.
- `loader.blood`: `PROXY_MAX_DIM = 16384`, `pub fn oversize_proxy_dims(...)` (fit-to-window target,
  halved until ≤ MAX_PIXELS and ≤ 16384 per axis), private `load_oversize_proxy`; the non-JPEG
  `load_file_for_view` tail falls back to it on `.TooLarge` (JPEG DCT LOD path untouched). Returns
  `lod: true` with `full_w/full_h` = native dims. `load_file`, `load_full_from_file` and
  `load_bytes` stay strict (`.TooLarge`), so save/copy on such a proxy refuse via `materialize_full`
  instead of writing the downscaled pixels; no zoom refinement for these proxies (upscaled beyond
  fit) and the info panel shows preview.
- `testdata/oversize.png`: 9000×8000 RGBA fixture (310 KB; red field with a green center).
- Tests: `wic_tests.blood` (probe, scaled decode colors, clamps, over-cap rejection);
  `loader_tests.blood` (`oversize_proxy_dims` budgets, fit proxy 761×676, 2x DPI 1521×1352, full
  loaders still `.TooLarge`, invalid stage `.TooLarge`).

Verified: `blood check` ok, `blood test` 132/132, `blood lint` 0 imgv findings, C shim
`-Wall -Wextra -Wpedantic` clean, `blood build imgv.main -o dist\imgv.exe` ok. Live (1080×720):
`copy3.png` opens at fit (4%, footer `PNG RGBA 8.8 MB 28800 × 9976 px 96.0 × 33.3 in`, WS 114 MB);
`LOGO CAFE.png` (71.8 MP) opens (WS 113 MB, 8%); `copy.png` (34.6 MP, under cap) keeps the
full-res path (WS 373 MB).

Review (fresh read-only subagent): no blocking findings; applied nits (NaN-safe stage/scale guard,
`load_bytes` `.TooLarge` assertion, extern/C doc comments). Left as-is: the fit proxy does not
refine for zooming past fit, JPEGs above 64 MP still take the old error, and save/copy on such a
proxy refuse with "Couldn't load full resolution".
