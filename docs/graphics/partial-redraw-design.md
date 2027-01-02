# Partial redraw in c3ui (design note)

Status: **design only, nothing implemented**. The work is a follow-up branch that starts after
`input-followup`, `compositor-perf` and `apps-files-textedit` are merged. It changes
`sdk/rust/meokit/src/ui.rs` and `gfx.rs` and no app.

## The cost to remove

Measured in [text-input.md](../ui/text-input.md), section 6 (Editor, 800x600, `-icount shift=0`): one key
costs 139.6 ms, of which the app draws its whole window twice (2 x 18.5 ms) and the display server
composites the whole screen twice (2 x 47.5 ms). An untouched window is also redrawn and composited every
500 ms for the caret: three idle windows cost 23.9 % of a host core against 5.8 % for an empty desktop.

Three changes, each useful alone, in this order:

1. one drawn frame per key instead of two;
2. present only the rectangle that changed;
3. the caret blinks without running the app's closure.

## 1. One drawn frame per key

**Why there are two passes today.** c3ui is immediate mode: the closure both handles the event and
draws. A widget that reacts to the event is drawn with the new state, but everything the closure drew
*before* it in the same pass still shows the old state (a label above the button that changes it, a
toolbar that depends on the list selection below it). So `run` calls the closure a second time with no
input, and that second frame is the correct one. The first frame is published anyway, and composited.

**What breaks with a single pass.** Exactly those earlier widgets: they would stay stale until the next
event or tick. So the second call stays.

**Change.** The first call (the one that carries the event) runs with drawing switched off: `Surface`
gets a `dry` flag, every primitive returns at once, layout and input handling run as usual, and `end()`
neither copies nor presents. The second call draws and presents. Behaviour is the same as today minus a
frame nobody should have seen. Frames without an input event (tick, `request_frame`) already run once and
are not changed. Text measuring does not draw and is not affected.

## 2. Damage without a widget tree

The closure still runs in full and decides what is drawn; nothing is retained per widget. What is added is
a way to know, after a frame, which part of it differs from the previous one:

- The window is divided into a fixed grid of 32x32 px cells. `Ui` holds two arrays of one 64-bit hash per
  cell (previous frame, this frame). They are allocated with the back buffer when the window is created
  or resized (about 33 KB for 1920x1080), never per frame.
- Every `Surface` primitive (fill, rrect, border, shadow, gradient, line, circle, text) folds its
  arguments and the current clip into the hash of each cell its bounding box touches. The fold depends on
  order, so drawing the same things in another order counts as a change. All drawing in c3ui and in apps
  (`ui.canvas()`) goes through these primitives, so nothing can bypass it; a primitive added later must
  hash itself or mark its cells as changed.
- At `end()` the two arrays are compared. The changed cells give up to four rectangles (rows of adjacent
  changed cells joined, the rest merged into the nearest). Only those are copied from the back buffer to
  the window and passed to `win_present_rect`. If no cell changed, nothing is copied and nothing is
  presented, so the display server does no work at all (a pointer move over plain background, a tick with
  nothing to show).

This removes the copy and almost all compositing, but the app still paints its whole back buffer once.
Whether that matters is decided by measurement after step 2. If it does, step 2b: the dry pass of step 1
is followed by a second dry pass that only hashes (the state is settled then), the damage is computed,
and the drawing pass runs with the surface clipped to the damaged rectangles, so primitives outside are
rejected before they touch a pixel. That is three closure runs, two of them without pixels; it is only
worth it if a dry run costs well under a millisecond, which must be measured first.

**Fallbacks to a full redraw.** Most need no code, because the hashes differ by themselves: theme or
accent change (every color differs), a dialog opening or closing (the dim layer covers the window),
scrolling (every visible line moves). Explicit invalidation (previous hashes cleared, whole window
presented) is needed only where the pixels are lost: the first frame, a resize, and a new window surface.
An escape hatch `ui.redraw_all()` forces it. A hash collision would leave a stale cell until its content
changes again; 64-bit hashes make that negligible, and a full redraw happens on every resize anyway.

**Scrolling in Editor stays as it is.** `text_area` draws only the visible lines today and keeps doing
exactly that; it does not know about damage. A scroll changes the hashes of the text area's cells, so the
text area is presented as one rectangle. No scroll-blit, no per-line bookkeeping, no change to the
widget. The added cost is one hash fold per primitive.

## 3. Caret blink

Today `run` wakes every 500 ms in every app, focused or not, and redraws everything.

- A text widget that draws a caret records its rectangle in `Ui` (one `Option<Rect>`; the pixels under it,
  at most 2x64, are kept in a fixed array). The back buffer holds the frame without the caret.
- `run` waits with a 500 ms timeout only while the window is focused and a caret was recorded. On timeout
  it toggles the caret directly: writes the caret or the saved pixels into the window and calls
  `win_present_rect` for that rectangle. The closure does not run.
- Otherwise it waits with `WIN_WAIT_FOREVER`. A window without a caret, or in the background, costs
  nothing.

**Frames without input must stay possible.** `request_frame()` from `apps-files-textedit` (Files copies a
large file a piece per frame behind a progress dialog) keeps its meaning: the next wait is a poll
(`win_wait` with timeout 0) and the closure runs again at once, one drawn pass. With step 2 a frame in
which the progress bar did not move a pixel presents nothing. For apps that today rely on the silent
500 ms tick to refresh (Task Manager figures, a clock), a timed variant is added:
`request_frame_in(ms)`, called every frame like `request_frame`, which bounds the wait.

## What app authors must and must not do

- Nothing changes for an app that only reacts to input.
- An app that shows something changing on its own calls `request_frame()` (as fast as possible) or
  `request_frame_in(ms)` (periodic) every frame while that is so. Relying on the 500 ms tick stops working.
- Draw only through `Surface` primitives. Do not keep pixels from an earlier frame or expect the first of
  the two passes to be visible.
- Keep the closure free of side effects that must happen once per event *and* depend on drawing; it runs
  twice per event, as today.

## Risks

- An app that depended on the tick and was not moved to `request_frame_in` freezes its figures. Mitigation:
  list them during the port (Task Manager, System Settings date pane) and test each.
- A primitive that forgets to hash leaves stale pixels. Mitigation: one helper that every primitive calls,
  and a debug build flag that presents the whole window every frame and compares screenshots.
- Shadows and anti-aliased edges reach outside the cell of their nominal rectangle; the bounding box used
  for hashing must be the drawn one (blur and offset included).
- Step 2b triples the closure runs; it is not done unless the measurement asks for it.

## Measurement and targets

Same tools as today, same scenario (Editor, 800x600, 50 keys, `-icount shift=0`, median):
`make BUILD=build-lat SOC_CFLAGS=-DINPUT_LATENCY` and the `[lat]` lines, plus the 60 s host-CPU check of an
idle desktop with System Settings, Editor and Files open.

| | Today | After 1 | After 1+2+3 with `compositor-perf` |
|---|---|---|---|
| Frames drawn / composites per key (`first` = `app`, `ncomp`) | 2 / 2 | 1 / 1 | 1 / 1 |
| Key to screen, short line | 139.6 ms | about 75 ms | 35 ms or less |
| Key to screen, 401 KB document | 162.6 ms | about 90 ms | 50 ms or less |
| Three idle windows, host CPU | 23.9 % | 23.9 % | within 1 point of the empty desktop (5.8 %) |
| Presents while nothing changes | 2 per second per window | same | 0 |

The large document carries about 14 ms more per frame inside `text_area`; that is an editor cost and not
part of this work. The 2b step is taken only if app drawing is still above 10 ms per key after step 2.
Scrolling a large file in Editor and the Files copy with its progress dialog are checked before and
after and must not get slower.

## Needed from the other branches

`compositor-perf` (read at fa38dfc):

- `win_present_rect(id, x, y, w, h)` as it is there: client coordinates, clipped to the window, callable
  several times per frame, parts covered by other windows not composited.
- One change asked for: it keeps a single bounding rectangle per window, so the two places that change
  for a typed character (the caret line and the status bar at the bottom) become one rectangle covering
  most of the text area. Keep a small list per window (four, joined with the rule the damage list already
  uses) instead of one union.
- `win_set_title` should damage only the title bar; it sets `scene_dirty` (whole screen) today.
- Optional: wake the display server on a present instead of waiting for its 8 ms poll (`wait` is 7.5 ms of
  every key today).
- After a resize the app presents the whole window once; the clamp in `collect_presents` already covers
  the frame in between.

`apps-files-textedit`:

- `request_frame()` with its current meaning; its `ui.rs` is the base this work is written on.
- Its modal layer and dialogs need nothing special: they draw through the same primitives.
- Agreement that `request_frame_in(ms)` replaces the implicit 500 ms tick for apps that refresh by
  themselves.
