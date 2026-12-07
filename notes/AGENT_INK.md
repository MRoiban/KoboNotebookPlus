# Agent ink bridge

`src/agent_bridge.cc` lets a program on the dev machine put ink on the open
notebook page and switch notebook tools. The client is `kobo-touch ink`
([kobo-touch](https://github.com/MRoiban/kobo-touch), `docs/INK.md`), which
turns SVG and text into strokes; the plugin side stays thin because every
plugin change costs a reboot.

Verified on the Elipsa 2E, firmware 4.38.23852, on 2026-11-30: pen strokes
with every pen type and size, both erasers, lasso select and drag, undo,
interruption by a real touch, and persistence across closing the notebook.

## How ink gets in

No MyScript entry point is called. The bridge sends ordinary `QTouchEvent`s to
the `IInkNotePadWidget`, built to look exactly like the real stylus:

```text
QTouchEvent (TouchBegin / TouchUpdate / TouchEnd)
  device  = the real QTouchDevice of type TouchScreen
  point   = one TouchPoint, flags = Pen, screenPos = global pixel, pressure
  time    = strictly increasing synthetic timestamp
        |
        v   QCoreApplication::sendEvent(notebook, &event)
IInkNotePadWidget::event()                         libiinknote ELF 0x67960
  GestureMixin::touchEventHasPen(event)            libnickel
    true when device->type() == TouchScreen and any point has flags & Pen
        |
        v
IInkNotePadWidget::stylusTouchBegin/Update/End     ELF 0x622a4 / 0x57d94 / 0x57e54
  -> EditorWidget::stylusTouchBegin/Update/End     libiinkuiref 0x1d710 ...
       rounds screenPos, mapFromGlobal, emits pointerDown/Move/Up
```

What the disassembly shows, and what the bridge does about it:

- **Coordinates are global screen pixels.** `EditorWidget` rounds
  `screenPos()` to whole pixels and maps it into itself. The editor widget
  fills the window on the Elipsa 2E, so ink coordinates equal screenshot
  pixels. Sub-pixel positions are lost, so the client resamples to about 3 px.
- **`TouchCancel` does not end a stroke.** `event()` returns early for it.
  Every exit path therefore sends a `TouchEnd` (`closeOpenStroke`).
- **`touchEventHasPen` dereferences the event's device.** The bridge takes a
  real `TouchScreen` device from `QTouchDevice::devices()` and refuses to send
  anything without one.
- **Stroke begin can change the tool.** `stylusTouchBegin` compares
  `StylusManager::tool()` (0 pen tip, 1 eraser end, 2 side button) with the
  value it stored at `IInkNotePadWidget+0xa0`; when they differ it selects the
  eraser (`+0xb8`), the highlighter, or the pen again. A blind stroke could
  therefore erase. The bridge refuses a stroke unless the two values match
  **and** `activeTool()` is the tool the request names, and checks
  `activeTool()` again right after the begin event.
- **The active tool is whatever the user has.** A stroke sent with an eraser
  erases, and one sent with the lasso selects (or drags a selection). That is
  how the client offers those tools.

`StylusManager::tool()` is resolved by name and called only when its machine
code is byte-identical to the getter audited in firmware 4.38.23852
(`ldr r0, [r0, #8]`). On any other code, including 4.38.23697 if it differs
there (not checked), strokes stay disabled.

## Tools

`IInkTool` values (`IInkNotePadWidget::setActiveTool`, ELF 0x62194):

| Value | Tool |
|---:|---|
| 1 | Object eraser |
| 2 | Brush eraser |
| 3 | Highlighter |
| 4 | Ballpoint pen |
| 5 | Fountain pen |
| 6 | Calligraphy pen |
| 7 | Brush |
| 8 | Lasso |

The bridge switches tools by emitting the stock toolbar's own signals through
Qt's meta-object system, the same thing the stock menus do:

- `IInkToolBar::toolUpdated(IInkTool)` for erasers, the lasso, and to cross
  between the pen family and the highlighter;
- `IInkToolBar::toolThemeUpdated(IInkToolTheme&)` for a pen type with a size
  index (0..4) and shade index (0 black .. 4 lightest gray).

`IInkToolTheme` is 40 bytes: tool, brush size (double), `QColor`, size index,
colour index. The bridge copies the theme the notebook holds (`+0xc0` pens,
`+0xe8` highlighter), changes it with the library's own
`IInkToolTheme::setTool/setBrushSizeIndex/setBrushColorIndex` (pinned), and
emits it. `setToolTheme` (ELF 0x62200) files a theme under the pen or the
highlighter according to the tool that is active when it arrives, so the
bridge crosses families with `toolUpdated` first; sending a highlighter theme
while a pen is active would overwrite the pen's saved size.

## Transport and protocol

Requests are files on tmpfs, never on the FAT partition. The client writes
`/tmp/knp-agent/in/<id>.tmp`, renames it to `<id>.json`, and polls for
`/tmp/knp-agent/out/<id>.json`. `<id>` is 1–64 characters of `[A-Za-z0-9_-]`.
A `QFileSystemWatcher` on the inbox wakes the bridge on Nickel's GUI thread.

```json
{"op": "status"}
{"op": "tool", "tool": 5, "size_index": 2, "color_index": 0}
{"op": "strokes", "tool": 4, "strokes": [[x0, y0, x1, y1, ...], ...],
 "batch": 16, "point_ms": 4, "gap_ms": 80, "pressure": 0.5,
 "count": true, "wall_gap_ms": 0, "wait_idle": false, "idle_timeout_ms": 1500}
{"op": "undo", "count": 3}
{"op": "redo", "count": 1}
{"op": "page", "to": "next"}          // or "prev", or a page number from 1
{"op": "layer", "action": "list"}     // or "add", or "select" with "layer": N
{"op": "background", "action": "list"}
{"op": "background", "id": "Ruled", "propagate": true} // templates only; updates notebook template by default
{"op": "add_image", "action": "list"}
{"op": "add_image", "action": "clear"}                 // restores clean template on this page only
{"op": "add_image", "id": "Agent_0123456789ab", "image": "<file name>",
 "fit": "contain", "box": [0, 0, 1404, 1872], "blend": "over",
 "replace": false, "propagate": false}
{"op": "selection", "action": "select", "box": [100, 200, 400, 300], "show": false}
{"op": "selection", "action": "move", "box": [100, 200, 400, 300], "dx": 200, "dy": -50}
{"op": "selection", "action": "resize", "box": [100, 200, 400, 300], "scale": 1.5, "rotate": 15}
{"op": "selection", "action": "delete", "layer": 2}
{"op": "selection", "action": "copy", "box": [100, 200, 400, 300]}
{"op": "selection", "action": "paste", "at": [700, 900]}
{"op": "selection", "action": "duplicate", "box": [100, 200, 400, 300], "dx": 300, "dy": 0}
{"op": "selection", "action": "restyle", "all": true, "style": "color: #000000;"}
{"op": "selection", "action": "convert", "box": [100, 200, 400, 300], "state": "digital-edit"}
{"op": "selection", "action": "clear"}
{"op": "cancel"}
```

Every reply has `ok`, and `status` with: `protocol` (4), `notebook`, `page`
(`x,y,w,h`), `page_label` ("78 OF 82"), `page_number`, `page_count`,
`ink_strokes`, `engine_idle`, `background`, `notebook_template`,
`base_template`, `can` (which of `ink_count`, `idle`, `pages`,
`layers`, `backgrounds`, `add_image`, `notebook_template`, `selection`,
`selection_transform`, `selection_erase`, `selection_copy_paste`,
`selection_duplicate`, `selection_style`, `selection_convert` this build and
firmware offer), `file`, `active_tool`, `user_tool`, `eraser_tool`,
`stylus_tool`, `last_stylus_tool`, `pen` and `highlighter` themes,
`lasso_available`, `menu_open`, `busy`. Errors add `error` and `detail`.

- **`ink_strokes`** is the stroke count of the showing page, read from the
  notebook's own data (`atk::core::Page::ink()` then
  `Ink::getStrokeCount_()`). It covers every layer. A pen stroke adds exactly
  one, including a one-point stroke. It is the measure of whether ink landed.
- **`engine_idle`** is `EditorImpl::isIdle()`. After a pen-up the engine stays
  busy for about a second; with strokes arriving back to back it commits them
  in bursts of about five.
- **`strokes` with `"count": true`** replies with `ink_before` and
  `ink_counts` (the page count read before each following pen-down, and once
  more after the engine has settled), `elapsed_ms`, `idle_wait_ms`,
  `idle_timeouts` and `busy_at_pen_down`. `wall_gap_ms` adds real time between
  strokes; `wait_idle` holds each pen-down until the engine is idle (about
  one stroke per second: only useful for attributing a loss to one stroke).
- **`page`** uses the stock `IInkNotePadWidget::swipePage`, the same call a
  swipe makes. A jump of more than one page first checks that the widget's
  scroll value is the page index.
- **`layer`** runs the plugin's own layer code without the popup. `list`
  returns the page's layers bottom to top with `number`, `name`, `id`,
  `active`. `add` saves a notebook backup, appends a layer and makes it
  active. There is no delete: that needs the user's confirmation.
- **`background`** changes the page's **template** (`Ruled`, `DotNarrow`,
  `None`, custom templates — never `Agent_*` images). By default
  (`"propagate": true`) it also updates the notebook's defined template in
  `templates/notebook-templates.json`, matching Kobo's "Change page background"
  picker (`src/notebook_templates.cc`).
- **`add_image`** is a separate operation that composites an uploaded PNG or
  JPEG (`/tmp/knp-agent/files/<file name>`, up to 24 MB and 16 megapixels)
  **over the showing page's current background** (or over `base_template` when
  `"replace": true`) inside `box` (`[x, y, w, h]`, default full page), using
  `fit` (`contain`, `cover`, `stretch`) and `blend` (`over` or `multiply`).
  The result is written to
  `.kobo/iink/custom-notebook-templates/backgrounds/Agent_<12 hex>.png` and
  saved via `widgetSave`.
- **`selection`** (`src/agent_selection.cc`) drives MyScript's `atk::core::Selection`
  and `myscript::iink::EditorImpl` directly without simulating lasso strokes or
  opening the selection popup menu. Coordinates are screen pixels, mapped to/from
  model mm through `RendererImpl::getViewTransform()`. Selectors accept `box`
  (`[x,y,w,h]`), `polygon` (`[[x,y],...]`), `circle` (`[cx,cy,r]`), `layer` (1-based
  number, standalone or intersected with geometry), `all`, or `current`, with
  `adjust_strokes` (default `true`) snapping to whole stroke boundaries. Actions:
  `select`/`inspect` (read-only count + bbox; `show: true` highlights on screen),
  `clear`, `move` (`dx/dy`, `to`, `center_to`), `resize`/`transform` (`scale`,
  `sx/sy`, `to_box` with `keep_aspect`, `rotate`, `anchor`), `delete`/`erase`,
  `copy`, `paste` (`at: [x,y]`, persists across pages), `duplicate` (direct
  `atk::core::Page::paste` + optional transform inside an `atk::core::Transaction`),
  `restyle` (`EditorImpl::applyStyle`), and `convert` (`EditorImpl::convert`).
  All 23 `libiink.so` symbols are VMA-pinned and verified in
  `scripts/verify-layer-abi.py`; all mutating actions refuse while `engine_idle` is
  false.
  `.kobo/iink/custom-notebook-templates/backgrounds/<id>_condor.png` and
  registered in the renderer map (invisible in the paper picker, reloaded at
  startup). **`propagate` defaults to `false`**: before changing the showing
  page, the plugin captures the notebook's current template if none is recorded
  yet, and leaves the notebook's defined template untouched. When Nickel
  appends a new page inside `IInkNotePadWidget::onContentChanged`, the hook in
  `src/notebook_templates.cc` rewrites the newly created page's
  `kobo.backgroundType` to the notebook's defined template instead of letting
  it inherit the image from the last page. Passing `"propagate": true`
  (`--apply-to-new-pages`) explicitly opts in to making future new pages
  inherit the image. `{"op": "add_image", "action": "clear"}` restores the
  showing page to its clean base template.
- `page`, `layer`, `background`, `add_image`, `undo` and `redo` answer
  `engine-busy` unless the engine is idle (see the reboot below).

Rules the bridge enforces:

- one stroke job at a time (`busy`); nothing is queued;
- a notebook must be visible, with no popup or modal on top (`not-usable`);
- every point of a stroke request must lie inside the page, or the whole
  request is refused (`point-outside-page`); the client does the clipping;
- `strokes` must name the expected tool (`tool-guard`);
- at most 20,000 strokes and 400,000 points per request, 8 MB per file.

A stroke job runs from a timer, `batch` points per 8 ms tick and at most one
stroke per tick, so Nickel stays responsive. While it runs, an application
event filter watches for spontaneous touch, tablet, mouse or key events: real
input lifts the bridge's pen immediately and ends the job (`interrupted`).

## Things learned on the device

- Kobo appends a new blank page when the last page of a notebook gets ink.
- A lasso stroke opens the stock selection menu from inside the `TouchEnd`,
  so the job is finished before the next usability check.
- The notebook's undo history is not a complete record: after one 120-stroke
  drawing only its last ~70 strokes could be undone, while 100- and 160-stroke
  runs undid completely. The client therefore verifies a rollback against a
  screenshot taken before the drawing, and removes leftovers with the object
  eraser.
- The brush eraser splits strokes, and the engine re-renders the pieces of a
  fountain-pen stroke thicker than the original.
- Pacing does not affect quality: 16 or 64 points per tick draw the same as 4.
- A stroke only a pixel or two long becomes a speck the object eraser can
  hardly hit. The client draws such marks as a tiny loop.
- **Dropped strokes could not be reproduced** (measured 2026-12-01 with
  `ink_strokes` on the two scratch notebooks: about 13,000 strokes, none
  lost). Ideapad, where the loss was seen, was not re-measured. Every case
  below landed completely: 3,820
  strokes on one page; a pen-size switch before each of 12 batches; the
  1,963-stroke vector sheet in one unchecked pass on a 5-page and on a
  100-page notebook; the original 3,206-stroke traced drawing that "lost a
  third" on 2026-11-30; strokes of 1 point, 2 px, 3 px and 6 px; three passes
  over the same lines; zigzags over existing ink.
- What the 2026-11-30 loss was is still open. One resemblance: running
  `undo --last` on the 1,963-stroke sheet left 1,570 strokes and a page that
  looked like that failed drawing (frames gone, gaps at random), so a partial
  undo or erase is a candidate. Whether one ran that day was not checked.
  Separately, the screenshot check misreports: of 100 two-pixel strokes that
  the notebook counted, it saw 2.
- **Drawing slows as the page fills**: 47 strokes/s on an empty page, 35 at
  600 strokes, 14 at 1,800, 9 at 3,400. A stroke costs about 21 ms plus
  0.024 ms per stroke already on the page; a point about 1.2 ms. The whole
  1,963-stroke sheet takes 119 s.
- **Points must stay dense.** Sending only the corners of each line (3,523
  points instead of 12,034) saves a third of the time, but the engine then
  rounds rectangles into blobs. The client keeps its 3 px step.
- **Undo does not reach far.** 1,963 undo steps plus 1,963 object-eraser taps
  removed 393 of 1,963 strokes. Measured later the same day with the count:
  of a 400-stroke drawing, 52 undo steps removed a stroke and the rest did
  nothing. Earlier runs undid 100 and 160 strokes completely, so the depth
  is not a fixed number. A reliable "remove what the agent drew" needs
  another route; the candidate is to draw on a layer of its own and erase on
  that layer only (the plugin's erasers are layer-aware).
- **Layers work through the bridge** (2026-12-01, scratch notebook): list,
  add, select 1, select 2, with text written between the calls and every
  stroke counted; an out-of-range number answers `no-such-layer`. That each
  stroke went to the layer that was active was not checked separately.
- **Backgrounds work** (2026-12-01): a 900 × 600 PNG and a JPEG photo were
  set with `contain` and `cover`; first use took 2.4 s including the upload,
  reuse 1.5 s; the photo's paper file is 1.3 MB. The paper was still there
  after a restart, and blank, a built-in paper (`Ruled`) and a stored
  picture each showed at once when set.
- **Unexpected reboot, 2026-12-01.** Right after those 1,963 undo steps and
  1,963 eraser taps, a `page next` request never answered and the Kobo came
  back with an uptime of 0 minutes. The engine was still working (the stroke
  count was still falling). The plugin log ends before the page-turn trace,
  so the stop was in or before `swipePage`. Storage was clean afterwards
  (`dosfsck -n`: no errors, same 752 files). No kernel log survived (no
  pstore, no `last_kmsg`). Cause not confirmed. Since then the client waits
  for an idle engine before `page`, `layer`, `undo` and `redo`, stops undoing
  when a batch of steps removes nothing, and no longer sweeps with the eraser
  when more than 150 strokes are left. The bridge-side `engine-busy` refusal
  and a trace line before the page turn were installed later that day
  (sha256 `2f98d470…`); the refusal itself has not been triggered. Page
  turns on an idle engine worked before and after (about 20 in all).
- The page is 1404 × 1872 at 0,0 with the toolbar open or closed, on both
  notebooks checked this way (created-empty, large). The client hardcodes it
  and refuses to draw if the Kobo reports anything else.
- `kobo-touch` taps work with the framebuffer at `rotate=1` (2026-12-01).

## Direct engine requests

Protocol 5 (`agent_content.cc`). Each request has its own `status.can` flag
and stays off when its pinned symbols do not match.

Run on the device on 2026-12-07 (build 518b4c2b, scratch notebook): every
`can` flag was true; `read strokes` returned three test strokes at the exact
pixels they were drawn at (so the points are in the renderer's model space);
`read jiix`, `svg` and `html` returned content; `read text` on a Raw Content
page came back `read-failed` ("export operation failed"), which is the
engine's refusal; `menu show`/`hide` and `save` worked. **Not yet run:**
`close`, `page clear`, `page delete`, and the protocol 4 page and layer
edits. **Defect found:** `selection` `select` works, but `move` replied ok
with `method: editor` and moved nothing (same box, same stroke points, same
screen). Testing stopped there; the cause is not known.

Second run the same day: `page duplicate` (15 → copy at 16) and `page move`
(16 → 14) both replied ok. But from 17:07:04 Nickel logged
`IInkNotePadWidget::save() "NO_SUCH_FILE: save2_"`, then `INVALID_STATE`, and
the notebook file was left as `created-empty.nebo~` with no
`created-empty.nebo`; Nickel's file scan then removed the volume from its
library. `layer add` was refused ("notebook path could not be verified")
because of that. The `~` file is a valid archive (74 entries; copy in
`~/Backups/kobo/`). A Nickel file-system sync and the `iink` parser process
started at 17:06:57, two seconds after the duplicate's backup; whether the
duplicate's two saves raced with them is not established. Testing stopped;
`close`, `page clear`, `page delete` and the layer edits remain unrun.

Third run (17:15–17:24 device time), scratch notebook only. Repair that
worked both times: leave the notebook with Back, `mv created-empty.nebo~
created-empty.nebo` over SSH, reopen (all pages present).
- Worked, file intact afterwards: plain stroke + `save` pairs, page turns,
  `page duplicate`, `page move`, `layer add`, `layer rename`.
- **Failed again:** `layer delete 2 --commit` on a page that had just been
  duplicated and moved, with one stroke on the new layer. The plugin's
  package save after the native delete threw ("notebook engine rejected
  it"), and the file was again left as `.nebo~` with a `-files` folder.
  Every later save logs `INVALID_STATE: save2_`.
- The bridge's `save` replies ok even when the stock save logged an error:
  it has no way to see the failure. It must check the file afterwards.
- The first failure (17:07) was the stock save at the start of `page move`,
  7 s after `page duplicate`, while Nickel's `iink` parser process was
  loading the same file. Not reproduced with plain saves 3 to 10 s apart.
- Still unrun: `close`, `page insert`, `page clear`, `page delete`.
Cause, as far as it is established (`notes/private/save-failure-analysis.md`
and the 18:09 run): the stock widget save ends by asking Nickel to re-read the
file, and Nickel's separate `iink` parser process then opens the notebook
while it is still open in the editor. A page or layer operation used to start
with a widget save and save again milliseconds later; the parser logged
"content package open error" in the same second as each failed operation.

Fixed in build bd35ee26 (2026-12-07): those operations start with the
package's own save (no parser wake-up) and end with one widget save; they
refuse to start when a `.nebo~` is present; the bridge refuses page and layer
edits for 20 s after any save it made (`save-settling`, the client waits);
`save` fails when the file is missing afterwards and `status.file_present`
reports it. With that build: insert, duplicate, move, duplicate, move, layer
add, layer delete, page clear, two page deletes and `close` ran in a row
with no failed save and no parser error.

Selection, same build:
- The engine acts on its own active selection. `move`, `resize`, `convert`,
  `copy` and `duplicate` now set the selection and use the one the editor
  hands back. A selection built by hand is silently ignored.
- **A Basic page's ink is one group, and transforms move the whole group.**
  A move of part of it is detected by comparing every stroke's end points,
  undone, and refused with `partial-group`. `move --all` and `resize --all`
  work. Nothing here moves part of a page's ink.
- `restyle` and `delete` act on exactly the selected strokes.
- `copy` and `paste` are stroke-exact, and `paste` puts the centre of the
  copied box at the given point (checked with one and with two strokes). It
  is confirmed by the stroke count (`nothing-pasted` otherwise).
- **The bridge's own `duplicate` action is wrong with an offset** (it moved
  the originals too). The client no longer calls it: `kobo-touch ink
  duplicate`, and `ink move` of part of a group, do select, copy, (delete,)
  paste, clear. Both were exact on the device. `--all` reports a
  meaningless box, so the client takes the box from `read strokes`.
- Ink on a deleted layer stays in the engine's stroke count and in
  `read strokes`, and `copy --all` copies it.
- After a failed `page move` the toolbar still showed the old page number
  while the bridge reported the new one.

```json
{"op": "read", "what": "strokes", "detail": 8, "box": [x, y, w, h]}
{"op": "read", "what": "text"}        // or "jiix" (+ "strokes": true), "html", "svg"
{"op": "menu", "show": false}
{"op": "close"}
{"op": "page", "action": "clear", "confirm": true}    // or "delete"
```

- `read strokes` walks `Ink::getStrokeAt_` (0xba7fa4) up to the engine's own
  stroke count, then `getSampleCount_` and `getPoints_`, and maps the points
  with the renderer's view transform. It fails with `read-failed` when the
  count is unknown or a stroke cannot be fetched; it never returns a short
  list as if it were complete. `stroke_total` must equal `ink_strokes`.
  Strokes of all layers come back; the engine gives no layer per stroke.
- `read text|jiix|html|svg` calls `EditorImpl::export_` (0x43c744) for the
  whole page with a parameter set from `EngineImpl::createParameterSet`
  (used only when the engine's vtable slot 0x24 is that function). The
  engine's temporary file is `/tmp/knp-agent/files/export.tmp`. Replies over
  1 MiB are refused with `too-large`. A type the page does not offer comes
  back as `read-failed`.
- `menu` calls `IInkNotePad::showNoteMenu` / `hideNoteMenu`.
- `close` saves, replies, and 150 ms later calls `IInkNotePad::quit`, the
  Back button's slot, if the notebook is still the visible view.
- `page clear` saves, backs the notebook up, then calls
  `IInkNotePadWidget::clear` and `IInkNotePad::refresh`, which is what the
  stock confirmation does. It does not save afterwards; the client waits
  for `engine_idle` and sends `save`. `page delete` saves, backs up, and
  calls `IInkNotePadWidget::deletePage`, which saves the package itself. A
  one-page notebook is refused with `last-page`.
- Inserting a page is client-side: Kobo keeps a blank page at the end, and
  `page insert N` moves it to position N.

Looked at and left out:

- **Opening or creating a notebook.** The stock open path skips the
  cloud-conflict check when called directly, and its addresses are known
  only for 23852. Open a notebook with taps.
- **`pointerEvents` stroke injection.** It bypasses the widget's handwriting
  mode and waveform handling, and its use off the render thread is unproven.
- **JIIX import and typed blocks.** The "add" action is unproven and
  "replace" clears the page.
- **Layer hide, reorder, merge; zoom.** The engine has no such functions.
- **Move a selection to another layer.** One candidate function, unproven.
- **PDF, PNG, DOCX export.** Needs the exporter object and the `iink`
  process over D-Bus; use Kobo's export menu. A screenshot gives a PNG.
- **A multi-finger "quinch" clears the page without asking.** Injected
  touches stay single-finger.

## Not done

- Pen events are not written to any input device; that would need a rule
  change in `AGENTS.md`.
- Typed text blocks (`Editor::addBlock`, `import_`) are untested. Pages here
  are "Raw Content", and the client draws text as strokes.
- Only firmware 4.38.23852 has been run. The bridge starts only when
  undo/redo and `activeTool` resolved at their pinned `libiinknote` addresses.
- Not exercised on the device: the tool guard with the pen's real eraser
  end; an `engine-busy` refusal; the eraser sweep of `undo --last` for a
  small leftover; backgrounds in exports, thumbnails and the sleep screen.
