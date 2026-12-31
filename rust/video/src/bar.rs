//! The control bar at the bottom of the window, over the picture.

use meokit::gfx::{font_height, text_width, Font};
use meokit::ui::{theme, Pointer, Rect, Ui};
use video_core::label;

/// The bar with the line above it.
pub const HEIGHT: i32 = 28;
const PAD: i32 = 8;
const GAP: i32 = 8;
const ICON: i32 = 12;
const VOLUME_W: i32 = 72;

pub struct State {
    pub playing: bool,
    pub position: i64,
    pub duration: i64,
    /// The subtitles button is on.
    pub subtitles: bool,
    /// The volume in percent; `None` for a film without sound, which has no volume controls.
    pub volume: Option<u8>,
    /// The film has sound and nothing comes out: the volume controls show it and are off.
    pub silent: bool,
    /// The window covers the screen.
    pub full: bool,
}

#[derive(Default)]
pub struct Input {
    pub play: bool,
    pub subtitles: bool,
    /// The full screen button was clicked.
    pub full: bool,
    /// The pointer on the slider, and the time under it.
    pub slider: Pointer,
    pub at: i64,
    /// Where the subtitles button ends: the right edge of its menu.
    pub button_end: i32,
    /// The volume icon was clicked.
    pub mute: bool,
    /// The volume slider is held: the percent under the pointer.
    pub volume: Option<i32>,
}

pub fn show(ui: &mut Ui, state: &State) -> Input {
    let (w, top) = (ui.w, ui.h - HEIGHT);
    let canvas = ui.canvas();
    canvas.fill(0, top, w, HEIGHT, theme::menu_bg());
    canvas.fill(0, top, w, theme::BORDER, theme::line());
    // the middle of the strip under the line, half pixels down
    let inner = top + theme::BORDER;
    let middle = |h: i32| inner + (HEIGHT - theme::BORDER - h + 1) / 2;

    let mut input = Input::default();
    let button_y = middle(theme::CTRL_H);
    ui.spacer(button_y);
    let last = w - PAD - theme::ICON_BTN_W;
    let end = last - theme::ROW_GAP - theme::ICON_BTN_W;
    ui.row(|ui| {
        ui.spacer(PAD);
        input.play = ui.glyph_button(if state.playing { "pause" } else { "play" }, true, false);
        ui.spacer(end - (PAD + theme::ICON_BTN_W + theme::ROW_GAP));
        input.subtitles = ui.glyph_button("sub", true, state.subtitles);
        input.full = ui.glyph_button(if state.full { "unfull" } else { "full" }, true, false);
    });
    input.button_end = end + theme::ICON_BTN_W;

    let (elapsed, total) = (label::clock(state.position), label::clock(state.duration));
    let text_y = middle(font_height(Font::Small));
    let elapsed_x = PAD + theme::ICON_BTN_W + GAP;
    let volume_x = end - GAP - VOLUME_W;
    let icon_x = volume_x - GAP - ICON;
    let right = if state.volume.is_some() { icon_x } else { end };
    let total_x = right - GAP - text_width(Font::Small, &total);
    let canvas = ui.canvas();
    canvas.text(Font::Small, elapsed_x, text_y, &elapsed, theme::text2());
    canvas.text(Font::Small, total_x, text_y, &total, theme::text2());

    let x0 = elapsed_x + text_width(Font::Small, &elapsed) + GAP;
    let track = Rect { x: x0, y: middle(theme::SLIDER_TRACK), w: total_x - GAP - x0, h: theme::SLIDER_TRACK };
    if track.w > theme::SLIDER_KNOB {
        slider(ui, state, track, &mut input);
    }
    if let Some(volume) = state.volume {
        let track = Rect { x: volume_x, w: VOLUME_W, ..track };
        if state.silent {
            volume_off(ui, volume, icon_x, track);
        } else {
            volume_controls(ui, volume, icon_x, track, &mut input);
        }
    }
    input
}

/// The area of the bar over a slider's track, as wide as its handle can reach.
fn grip(ui: &Ui, track: Rect) -> Rect {
    let half = theme::SLIDER_KNOB / 2;
    Rect { x: track.x - half, y: ui.h - HEIGHT, w: track.w + 2 * half, h: HEIGHT }
}

/// The position slider: the round handle stands with its middle at the position, also at both ends.
fn slider(ui: &mut Ui, state: &State, track: Rect, input: &mut Input) {
    input.slider = ui.pointer_area(grip(ui, track));
    let duration = state.duration.max(1);
    let along = i64::from((input.slider.x - track.x).clamp(0, track.w));
    input.at = along * duration / i64::from(track.w);
    let done = (i64::from(track.w) * state.position.clamp(0, duration) / duration) as i32;
    draw_track(ui, track, done, input.slider.held, false);
}

fn volume_controls(ui: &mut Ui, volume: u8, icon_x: i32, track: Rect, input: &mut Input) {
    let y = track.y + (track.h - ICON) / 2;
    let icon = ui.pointer_area(Rect { x: icon_x - GAP / 2, y: ui.h - HEIGHT, w: ICON + GAP / 2, h: HEIGHT });
    input.mute = icon.released && icon.over;
    ui.canvas().icon12(if volume == 0 { "mute" } else { "vol" }, icon_x, y, theme::text2());
    let knob = ui.pointer_area(grip(ui, track));
    input.volume = knob.held.then(|| ((knob.x - track.x).clamp(0, track.w) * 100 + track.w / 2) / track.w);
    draw_track(ui, track, track.w * i32::from(volume) / 100, knob.held, false);
}

/// The volume controls while nothing comes out: a red speaker struck through where the icon is, and the slider at
/// the user's level in the line color. Nothing of it takes the pointer.
fn volume_off(ui: &mut Ui, volume: u8, icon_x: i32, track: Rect) {
    let y = track.y + (track.h - ICON) / 2;
    ui.canvas().icon12("nosound", icon_x, y, theme::text_red());
    draw_track(ui, track, track.w * i32::from(volume) / 100, false, true);
}

/// A slider as the design draws it: `done` pixels of the track are filled, and the handle stands at their end.
/// `off`: it cannot be used, and the fill and the handle's outline are in the line color.
fn draw_track(ui: &mut Ui, track: Rect, done: i32, held: bool, off: bool) {
    let half = theme::SLIDER_KNOB / 2;
    let (r, b) = (track.h / 2, theme::BORDER);
    let canvas = ui.canvas();
    canvas.rrect(track.x, track.y, track.w, track.h, r, theme::line());
    canvas.rrect(track.x + b, track.y + b, track.w - 2 * b, track.h - 2 * b, r - b, theme::bar_bg());
    if done > 0 {
        canvas.rrect(track.x, track.y, done, track.h, r, if off { theme::line() } else { theme::accent() });
    }
    let (kx, ky) = (track.x + done, track.y + r);
    let ink = if off { theme::line() } else if held { theme::fg() } else { theme::text2() };
    canvas.circle(kx, ky, half, ink);
    canvas.circle(kx, ky, half - b, theme::bg());
}
