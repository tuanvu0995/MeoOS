//! Window and Area modes: a window that covers the screen and shows the picture taken when it opened, dimmed
//! outside the window under the pointer or the area being drawn. The bar and its menu are drawn on top.
//!
//! The picture, the windows on it and the selection are in real pixels, so that an area is exactly what is saved;
//! the bar, the menu and the label are laid out in logical ones, and so are the events (docs/graphics/ui-scale.md).

use super::controls::{menu_draw, menu_height, menu_hit, Action, Bar, BAR_GAP, BAR_H, MENU_W};
use super::{common, explain, failed, menus, pixel, Choices, Mode, Shot, Step, Window, EV_SCALE};
use alloc::vec::Vec;
use c3apps::realpx::px;
use c3pixel::xrgb::shade;
use capture_core::select::{self, Drag, Target, BIG_STEP, GRAB, HANDLES};
use capture_core::Rect;
use meokit::capture::{self, Picture, Source};
use meokit::gfx::{font_height, text_width, Font, Surface};
use meokit::{theme, win};

/// What lies outside the selection: the color laid over it and how much of it, in percent.
const DIM_DARK: (u32, u32) = (0x00_0000, 50);
const DIM_LIGHT: (u32, u32) = (0x28_241C, 42);

/// The logical pixel that holds the real pixel `v`, as the drawing library converts it (`gfx_unpx`).
fn logical(v: i32, percent: i32) -> i32 {
    (100 * v + 49).div_euclid(percent)
}

struct Overlay {
    screen: Picture,
    /// The interface size of the window, in percent, and its size in logical pixels.
    percent: i32,
    size: (i32, i32),
    targets: Vec<Target>,
    bar: Bar,
    bar_at: (i32, i32),
    /// The screen without the top bar and the dock: where the controls go.
    area: win::Rect,
    menu: bool,
    /// Area mode: the selection and the drag that changes it.
    selection: Option<Rect>,
    drag: Option<Drag>,
    /// Window mode: the window under the pointer.
    hover: Option<Target>,
}

impl Overlay {
    fn bounds(&self) -> Rect {
        Rect::new(0, 0, self.screen.w, self.screen.h)
    }

    /// The real pixel at the place of an event. The last column and row stand for the end of the screen, also
    /// where the interface size does not divide it.
    fn real_point(&self, x: i32, y: i32) -> (i32, i32) {
        let real = |v: i32, size: i32, end: i32| if v == size - 1 { end - 1 } else { px(v, self.percent) };
        (real(x, self.size.0, self.screen.w), real(y, self.size.1, self.screen.h))
    }

    fn menu_at(&self) -> (i32, i32) {
        let x = self.bar_at.0 + self.bar.options.x + self.bar.options.w - MENU_W;
        (x.max(self.area.x), self.bar_at.1 - menu_height() - 1)
    }

    /// Is (x, y) on the bar or the open menu?
    fn on_controls(&self, x: i32, y: i32) -> bool {
        let (mx, my) = self.menu_at();
        Rect::new(self.bar_at.0, self.bar_at.1, self.bar.w, BAR_H).contains(x, y)
            || self.menu && Rect::new(mx, my, MENU_W, menu_height()).contains(x, y)
    }

    fn lit(&self, mode: Mode) -> Option<Rect> {
        match mode {
            Mode::Area => self.selection,
            _ => self.hover.map(|t| t.frame),
        }
    }

    fn draw(&self, s: &mut Surface, choices: &Choices) {
        let lit = self.lit(choices.mode).and_then(|r| r.clip_to_rect(self.bounds()));
        let width = self.screen.w as usize;
        let (dim, percent) = if theme::is_dark() { DIM_DARK } else { DIM_LIGHT };
        for (y, row) in self.screen.px.chunks(width).enumerate() {
            let out = s.row_mut(y as i32);
            for (o, p) in out.iter_mut().zip(row) {
                *o = shade(*p, dim, percent);
            }
            if let Some(r) = lit.filter(|r| r.contains(r.x, y as i32)) {
                let b = ((r.x + r.w) as usize).min(out.len());
                let a = (r.x as usize).min(b);
                out[a..b].copy_from_slice(&row[a..b]);
            }
        }
        self.outline(s, choices.mode);
        if let Some(r) = self.selection.filter(|_| choices.mode != Mode::Window) {
            let label = select::size_label(r);
            let w = text_width(Font::Small, &label) + 16;
            let bottom = logical(r.y + r.h, self.percent);
            let below = bottom + 8;
            let y = if below + 20 <= self.size.1 { below } else { bottom - 28 };
            let x = logical(r.x, self.percent).min(self.size.0 - w);
            s.fill(x, y, w, 20, pixel(theme::menu_bg()));
            s.border(x, y, w, 20, 0, 1, pixel(theme::line()));
            s.text(Font::Small, x + 8, y + (20 - font_height(Font::Small)) / 2, &label, pixel(theme::fg()));
        }
        self.bar.draw(s, self.bar_at.0, self.bar_at.1, choices, self.menu);
        if self.menu {
            let (x, y) = self.menu_at();
            menu_draw(s, x, y, choices, true);
        }
    }

    /// The outline of the chosen window, or of the selection with its handles: placed to the real pixel, its
    /// lines as thick as the interface size makes them.
    fn outline(&self, s: &mut Surface, mode: Mode) {
        let accent = pixel(theme::accent());
        let size = (s.w, s.h);
        s.set_scale(100);
        (s.w, s.h) = s.real_size();
        let line = px(1, self.percent);
        if mode == Mode::Window {
            if let Some(t) = self.hover {
                let f = t.frame;
                s.border(f.x - line, f.y - line, f.w + 2 * line, f.h + 2 * line, px(5, self.percent), px(2, self.percent), accent);
            }
        } else if let Some(r) = self.selection {
            s.border(r.x, r.y, r.w, r.h, 0, line, accent);
            let (outer, inner) = (px(4, self.percent), px(4, self.percent) - line);
            for h in HANDLES {
                let (x, y) = h.point(r);
                s.fill(x - outer, y - outer, 2 * outer + 1, 2 * outer + 1, pixel(theme::on_accent()));
                s.fill(x - inner, y - inner, 2 * inner + 1, 2 * inner + 1, accent);
            }
        }
        s.set_scale(self.percent);
        (s.w, s.h) = size;
    }

    /// The shot the current selection stands for, if there is one.
    fn shot(&mut self, choices: &mut Choices) -> Option<Shot> {
        if choices.mode == Mode::Window {
            return self.hover.map(|t| Shot::Window(t.id));
        }
        let r = self.selection?;
        choices.area = Some(r);
        choices.store();
        let screen = core::mem::replace(&mut self.screen, Picture { px: Vec::new(), w: 0, h: 0 });
        Some(Shot::Area(r, Some(screen)))
    }
}

/// `Rect::clip_to` for a bounds rectangle at the origin.
trait Clip {
    fn clip_to_rect(&self, bounds: Rect) -> Option<Rect>;
}

impl Clip for Rect {
    fn clip_to_rect(&self, bounds: Rect) -> Option<Rect> {
        self.clip_to(bounds.w, bounds.h)
    }
}

fn open(video: bool) -> Result<Overlay, capture::Error> {
    // the picture and the list are taken before the covering window exists, so that it is in neither
    let screen = capture::capture(Source::Screen)?;
    let targets: Vec<Target> = capture::targets()?
        .into_iter()
        .filter(|t| !t.own)
        .map(|t| Target { id: t.id, frame: Rect::new(t.x, t.y, t.w, t.h), z: t.z })
        .collect();
    let bar = Bar::layout(video);
    let area = win::work_area();
    let bar_at = (area.x + (area.w - bar.w) / 2, area.y + area.h - BAR_GAP - BAR_H);
    Ok(Overlay { screen, percent: 100, size: win::screen_size(), targets, bar, bar_at, area, menu: false, selection: None, drag: None, hover: None })
}

pub fn run(choices: &mut Choices) -> Step {
    if choices.mode == Mode::Screen {
        choices.mode = Mode::Area; // opened by the area shortcut
    }
    let mut o = match open(choices.video) {
        Ok(o) => o,
        Err(e) => {
            failed(explain(e));
            return Step::Quit;
        }
    };
    o.selection = choices.area.map(|a| select::fit(a, o.bounds()));
    let Some(window) = Window::open(0, 0, o.size.0, o.size.1, win::COVER) else { return Step::Quit };
    o.percent = window.percent();
    let mut back = Vec::new();
    loop {
        menus::declare(window.0, choices);
        window.draw(&mut back, |s| o.draw(s, choices));
        let mut ev = match win::wait(window.0, u32::MAX) {
            Ok(Some(ev)) => ev,
            Ok(None) => continue,
            Err(()) => return Step::Quit,
        };
        // take every waiting event before drawing the next frame: a drag sends many moves
        loop {
            if let Some(step) = common(&ev) {
                return step;
            }
            let mut action = None;
            match ev.kind {
                EV_SCALE => return Step::Overlay, // the screen looks different now
                win::EV_KEY if ev.down != 0 => {
                    let step = if ev.mods & win::MOD_SHIFT != 0 { BIG_STEP } else { 1 };
                    let delta = match ev.key {
                        win::KEY_LEFT => Some((-step, 0)),
                        win::KEY_RIGHT => Some((step, 0)),
                        win::KEY_UP => Some((0, -step)),
                        win::KEY_DOWN => Some((0, step)),
                        _ => None,
                    };
                    let bounds = o.bounds();
                    match (delta, ev.key) {
                        (Some((dx, dy)), _) if choices.mode == Mode::Area => {
                            o.selection = o.selection.map(|r| select::move_by(r, dx, dy, bounds));
                        }
                        (_, win::KEY_ESC) => action = Some(Action::Close),
                        (_, win::KEY_ENTER) => action = Some(Action::Capture),
                        _ => {}
                    }
                }
                win::EV_MOUSE_DOWN if ev.button == 1 => {
                    let (mx, my) = o.menu_at();
                    if o.menu && menu_hit(ev.x - mx, ev.y - my).is_some() {
                        action = menu_hit(ev.x - mx, ev.y - my);
                    } else if o.on_controls(ev.x, ev.y) {
                        action = o.bar.hit(ev.x - o.bar_at.0, ev.y - o.bar_at.1);
                    } else if o.menu {
                        o.menu = false;
                    } else if choices.mode == Mode::Window {
                        let (x, y) = o.real_point(ev.x, ev.y);
                        o.hover = select::pick_window(&o.targets, x, y);
                        action = o.hover.map(|_| Action::Capture);
                    } else {
                        let (x, y) = o.real_point(ev.x, ev.y);
                        let drag = Drag::begin_near(o.selection, x, y, px(GRAB, o.percent));
                        o.selection = Some(drag.at(x, y, o.bounds()));
                        o.drag = Some(drag);
                    }
                }
                win::EV_MOUSE_MOVE => {
                    let (x, y) = o.real_point(ev.x, ev.y);
                    if let Some(d) = o.drag {
                        o.selection = Some(d.at(x, y, o.bounds()));
                    } else if choices.mode == Mode::Window && !o.on_controls(ev.x, ev.y) {
                        o.hover = select::pick_window(&o.targets, x, y);
                    }
                }
                win::EV_MOUSE_UP => o.drag = None,
                win::EV_MENU => action = menus::action(ev.key),
                _ => {}
            }
            match action {
                Some(Action::Close) if o.menu => o.menu = false,
                Some(Action::Close) => return Step::Quit,
                Some(Action::Capture) => {
                    if let Some(shot) = o.shot(choices) {
                        return Step::Take(shot);
                    }
                }
                Some(Action::Options) => o.menu = !o.menu,
                Some(Action::Mode(mode)) => {
                    choices.mode = mode;
                    choices.store();
                    o.drag = None;
                    if mode == Mode::Screen {
                        return Step::Bar;
                    }
                }
                Some(Action::Video(video)) => {
                    choices.video = video;
                    choices.store();
                    o.bar = Bar::layout(video);
                    o.bar_at.0 = o.area.x + (o.area.w - o.bar.w) / 2;
                }
                Some(Action::Save(save)) => {
                    choices.save = save;
                    choices.store();
                    o.menu = false;
                }
                Some(Action::Timer(t)) => {
                    choices.timer = t;
                    choices.store();
                    o.menu = false;
                }
                None => {}
            }
            ev = match win::wait(window.0, 0) {
                Ok(Some(next)) => next,
                Ok(None) => break,
                Err(()) => return Step::Quit,
            };
        }
    }
}
