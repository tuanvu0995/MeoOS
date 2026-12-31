//! The panel at the right: what plays now and what follows.

use alloc::vec::Vec;

use musiccore::library::SongId;
use meokit::gfx::Font;
use meokit::ui::theme::{self, BORDER};
use meokit::ui::{Rect, Ui, FILL};

use super::actions::{Action, Menu};
use super::draw::{self, rect};
use super::{bar_y, App, BODY_Y};

const ITEM: i32 = 40;

fn item(app: &App, ui: &mut Ui, r: Rect, id: SongId, behind: u32) {
    let lib = app.catalog.songs();
    let song = lib.song(id);
    app.cover(ui, rect(r.x + 8, r.y + 4, 32, 32), &[id], behind);
    draw::text(ui, Font::Body, r.x + 48, r.y + 2, r.w - 56, 18, lib.text(song.title), theme::fg());
    let second = if meokit::fs::exists(&lib.path(id)) { lib.text(song.artist) } else { "Not found" };
    draw::text(ui, Font::Small, r.x + 48, r.y + 22, r.w - 56, 16, second, theme::text2());
}

/// The panel, its line at the left included, in `r`.
pub fn panel(app: &App, ui: &mut Ui, r: Rect, out: &mut Vec<Action>) {
    draw::fill(ui, rect(r.x, r.y, BORDER, r.h), theme::line());
    let (x, w) = (r.x + BORDER, r.w - BORDER);
    draw::text(ui, Font::Body, x + 8, BODY_Y, 80, 28, "Queue", theme::fg());
    ui.region(rect(x + w - 65, BODY_Y + 4, 57, theme::CTRL_H), |ui| {
        if ui.button("Clear") {
            out.push(Action::ClearQueue);
        }
    });
    draw::fill(ui, rect(x, BODY_Y + 27, w, BORDER), theme::line());
    let Some(current) = app.playback.current() else { return };
    draw::text(ui, Font::Small, x + 8, BODY_Y + 28, w - 16, 20, "Playing", theme::text2());
    let now = rect(x, BODY_Y + 48, w, ITEM);
    draw::fill(ui, now, theme::hover_bg());
    item(app, ui, now, current, theme::hover_bg());
    draw::text(ui, Font::Small, x + 8, BODY_Y + 88, w - 16, 20, "Next", theme::text2());
    let top = BODY_Y + 108;
    let upcoming = app.playback.queue.upcoming().len();
    ui.region(rect(x, top, w, bar_y(ui) - top), |ui| {
        ui.scroll_view(FILL, upcoming as i32 * ITEM, ITEM, |ui, view| {
            let shown = view.visible_rows(ITEM, upcoming);
            for (i, id) in app.playback.queue.upcoming().enumerate().skip(shown.start).take(shown.len()) {
                let line = rect(view.rect.x, view.screen_y(i as i32 * ITEM), view.rect.w, ITEM);
                let at = ui.area(line);
                if at.hover {
                    draw::fill(ui, line, theme::hover_bg());
                }
                item(app, ui, line, id, if at.hover { theme::hover_bg() } else { theme::bg() });
                if at.double {
                    out.push(Action::SkipTo(i));
                }
                if at.menu {
                    out.push(Action::Open(Menu::Queued(i), ui.mouse));
                }
            }
        });
    });
}
