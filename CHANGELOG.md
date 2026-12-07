# Changelog

All notable changes to KoboNotebookPlus will be documented in this file.

## [Unreleased]

### Added

- New pages keep the notebook's template. Kobo copies the last page's paper
  onto each new page, so a picture on the last page used to spread to every
  page added after it. The plugin now records each notebook's template when
  it is picked in **Change page background** (or set through the agent
  bridge) and gives new pages that template. Stored in
  `.kobo/iink/custom-notebook-templates/templates/notebook-templates.json`.
- Agent bridge, protocol 3: `add_image` puts a picture over the showing
  page's current paper (template lines stay around and, with `multiply`,
  under it), in a box, on this page only unless `propagate` is set; `clear`
  restores the page's clean template. `background` is now for templates only
  and also sets the notebook's template unless `propagate` is false.

- Agent bridge, protocol 4: `selection` selects ink by box, polygon, circle
  or layer and moves, resizes, rotates, deletes, copies, pastes, duplicates,
  restyles or converts it without the lasso. `save` writes the notebook now.
  `page` with `action` duplicates or moves the showing page. `layer` can
  rename an added layer and delete the active one (`confirm` required).
- Agent bridge, protocol 5: `read` returns the showing page's strokes
  (bounding box and points in screen pixels) or the engine's text, JIIX, HTML
  or SVG export. `menu` shows or hides the toolbar. `close` saves and leaves
  the notebook as the Back button does. `page` with `action` `clear` or
  `delete` erases or removes the showing page; both need `confirm`, and both
  back the notebook up first. Run on the device on 2026-12-07; see
  `notes/AGENT_INK.md` for what works and what does not (`duplicate` with an
  offset is wrong; moves apply to a page's whole ink group).

### Fixed

- Page duplicate/move and layer add/delete could fail their save and leave
  the notebook as `NAME.nebo~`: their first save woke Nickel's parser
  process, which then held the file during the second save. They now start
  with the package's own save, and refuse to run when a `.nebo~` is present.

## [0.0.4-alpha] - 2026-12-02

### Added

- Three-finger double tap in a notebook: two quick three-finger taps in the
  lower-left part of the page switch to the lasso, and the same gesture
  switches back to the pen. In the upper-left part it flips the eraser type.
  See `notes/PASSIVE_INPUT.md`.
- Agent ink bridge: `kobo-touch ink` can draw strokes on the open notebook
  page and switch tools (pen type, size and shade, erasers, lasso), with undo
  and redo. Strokes are replayed as pen-flagged touch events through the stock
  stylus handlers; no MyScript entry point is called. Requests travel as files
  under `/tmp/knp-agent` (tmpfs). A stroke is refused unless the notebook's
  tool matches the request, and real input stops a drawing at once. See
  `notes/AGENT_INK.md`.
- Agent ink bridge, protocol 2: every reply reports the showing page's stroke
  count (read from the notebook's own data), whether the engine is idle, and
  the page number and count. New requests turn pages (`page`: next, prev or a
  page number) and list, add and select layers (`layer`) without the menus.
  Stroke requests can return the stroke count after every stroke and take
  real-time pacing options. Page, layer, background and history requests are
  refused while the engine is busy.
- Page backgrounds from the agent bridge (`kobo-touch notebook background
  IMAGE`): a PNG or JPEG becomes the full-resolution paper of the showing
  page, at once and without a restart. Pictures are converted on the Kobo,
  stored once by content id under
  `.kobo/iink/custom-notebook-templates/backgrounds/`, kept out of the paper
  picker, and registered again at startup. MyScript is only read; pages and layers go through the
  stock page-turn call and the plugin's existing layer code.
- Support Kobo firmware `4.38.23852` alongside `4.38.23697`. In 23852 only
  `libnickel.so.1.0.0` moved: every libnickel function the plugin calls or
  hooks is instruction-for-instruction identical, only at new addresses.
  `libiink.so`, `libiinkuiref.so.1.0.0` and `iink` are byte-identical, and
  `libiinknote.so` changes only an embedded QSS resource. At init the plugin
  picks a libnickel address profile only when all 31 pins match exactly.
- `scripts/verify-layer-abi.py` selects its libnickel expectations by image
  SHA-256 and checks that the C++ profile column matches the library.

### Changed

- Page moves ~5.6x faster, duplicate ~2.2x, layer selection ~100x; they no
  longer force a full-screen e-ink refresh. Measured median synchronous /
  settled-paint times: moves **788 / 796 → 140 / 193 ms**, duplicate
  **1033 / 1117 → 465 / 787 ms**, layer selection **748 / 757 → 7 / 17 ms**
  (same boot, interleaved A/B, n=8–10 per variant; all 95% bootstrap CIs for
  timing differences exclude zero).
- Adding a layer no longer forces a full-screen refresh (the new layer is
  empty). Layer delete and cover changes keep theirs.
- Safety backups are reused when the notebook is unchanged since the plugin's
  previous operation of the same kind, detected from a digest of the archive's
  central directory (entry names, CRC-32s and sizes; 0.5 ms). A new backup
  costs ~90 ms on a 5 MB notebook (copy plus flash sync). Each backup folder
  now keeps only the 10 newest backups per notebook (identified by a tag of
  its path in the backup name; older untagged backups are never pruned). The
  free-space check still runs when a backup is reused.
- First notebook open after boot ~39% faster (tap to settled screen, median
  of 3 cold boots: **1876 → 1147 ms**). After boot, while idle, the plugin
  reads the notebook engine libraries ahead, loads Nickel's notebook plugin
  itself, and pre-decodes the backgrounds of the two most recently opened
  notebooks with Kobo's own loader. Kill switch: `prewarm=0` in
  `perf-experiment.txt`.
- Opt-in notebook-open diagnostics: `settle=1` now also times notebook open,
  and `profile-open=1` records a 1 ms wall-clock stack profile.

### Verification

- Deployed over SSH to a Kobo Elipsa 2E on `4.38.23852`: the 23852 profile
  was verified at boot, every feature hook installed, and the Layers popup,
  eraser size row, notebook menu items, and the native notebook-sleep settings
  rows all rendered and responded.

## [0.0.3-alpha] - 2026-07-17

### Added

- Add **Show notebook on sleep** to Kobo's native Energy saving and privacy
  settings, with **Cover** and **Current page** image choices.
- Show a notebook image only when sleep or power-off starts from a visible
  Advanced Notebook; books and all other views keep Kobo's stock cover flow.
- Composite current-page ink over the active built-in or custom paper
  template while preserving the notebook's live zoom, pan, and canvas offset.

### Fixed

- Suppress the stale book reading-status panel while a notebook image is
  substituted on the power view.
- Interpret MyScript export extents as left/top/right/bottom coordinates and
  apply the live renderer transform, preventing ink from being centered,
  shifted, stretched, or clipped by its content bounding box.
- Match Kobo's native two-column settings layout by placing the setting label
  on the left and the checkbox's **On** control on the right.
- Fall back safely to the normal book cover whenever the notebook is hidden,
  busy, invalid, or cannot be rendered.

### Verification

- Tested on Kobo Elipsa 2E (`condor`) firmware `4.38.23697` for notebook and
  book sleep routing, current-page ink/template alignment, and native settings
  alignment.
- Verified button sleep and power-off behavior with on-device notebook pages;
  the release remains pinned to this exact device and firmware.

## [0.0.2-alpha] - 2026-07-17

### Fixed

- Preserve the configured eraser width whenever Nickel switches between pen,
  object eraser, brush eraser, or the stylus hardware eraser.
- Reapply the eraser policy after firmware tool activation, so the highlighted
  object/brush mode and the engine's actual erasing behavior stay synchronized.
- Coalesce a guarded zero-delay replay after tool activation to cover cached
  erasers which Nickel restyles or replaces later in the same event cycle.
- Verify that eraser state replay leaves the selected notebook layer unchanged.

### Changed

- Replace the 8,000-line umbrella translation unit and all `.cc.inc` fragments
  with explicit firmware-resolution, runtime, hook, entry-point, visibility,
  menu, page, eraser, and layer translation units.
- Centralize firmware addresses in an immutable pin inventory and keep only two
  audited process globals (`gPluginState` and NickelHook's `info`).
- Add `make check` for artifact, binary-parity, globals-budget, and release-
  package verifier tests.
- Add GitHub CI which verifies firmware ABI pins, performs a clean NickelTC
  build, checks preview ABI and loader-visible parity, validates the exact
  two-file installer, and records SHA-256 checksums.

### Verification

- Tested on Kobo Elipsa 2E (`condor`) firmware `4.38.23697`, including pen and
  hardware eraser switching, both eraser policies and widths, layer selection,
  isolated erasing, previews, covers, templates, page tools, and library asset
  filtering.
- The release installer remains firmware-specific and contains only the ARM
  plugin plus the checksum-pinned stock `libiinknote.so`.

## [0.0.1-alpha] - 2026-07-16

### Added

- Native-style Layers popup anchored below the Advanced Notebook toolbar.
- Native MyScript document layers with add, select, and delete controls.
- Independent writing and erasing on the selected layer, including active-layer
  restoration when reopening notebooks and changing tools.
- Notebook-ratio layer preview thumbnails with bounded caching and deferred
  generation.
- Brush and object eraser modes with a native five-step eraser-size selector.
- Persistent eraser-size preferences synchronized with the stylus hardware
  eraser.
- Automatic `1404 x 1872` custom paper templates and writable first-page
  notebook covers.
- Cover-aware notebook thumbnails and persisted cover previews.
- Page duplication and reordering controls with backup and rollback safeguards.
- Support-image filtering so plugin PNG assets stay out of Home/My Books while
  remaining available to notebook template and cover pickers.
- Firmware ABI, relocation, artifact, and ARM verification tooling for
  reproducible NickelTC builds.

### Compatibility and cautions

- Experimental alpha tested only on Kobo Elipsa 2E (`condor`) firmware
  `4.38.23697`.
- Uses private firmware APIs pinned to exact symbols, vtables, and instruction
  sequences. Do not install it on another device or firmware revision.
- Back up the Kobo database, settings, and notebooks before installation, and
  test first with disposable notebooks.
- Kobo firmware and MyScript libraries are not release assets and must be
  supplied from the user's matching firmware when creating an install package.
- KoboNotebookPlus is not affiliated with or endorsed by Rakuten Kobo or
  MyScript.
