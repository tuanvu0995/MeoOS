//! Notifications: Do Not Disturb, and one switch per app that has ever posted one.
use crate::app_names;
use meokit::appicon;
use meokit::gfx::{font_height, Font};
use meokit::notify;
use meokit::settings;
use meokit::ui::{theme, Rect, Ui};
use alloc::string::String;

/// The switch column of the app table, the space before it included.
const SWITCH_COLUMN: i32 = 80;

/// Nothing is kept between frames.
#[derive(Default)]
pub struct State;

/// The name to show for a poster. Only the system's own programs get a friendly name: an installed app is
/// shown as `app:<id>` whatever it calls itself, so it cannot pass for a part of the system
/// (docs/ui/notifications.md, "Identity").
fn title(poster: &notify::Poster) -> String {
    match app_names::system_name(&poster.name).filter(|_| poster.system) {
        Some(n) => String::from(n),
        None => poster.shown_name(),
    }
}

pub fn page(ui: &mut Ui, _st: &mut State) {
    ui.section("General", Ui::group_height(1), |ui| {
        let mut dnd = settings::get_bool(notify::DND_KEY, false);
        if ui.toggle("Do not disturb", &mut dnd) {
            settings::set_bool(notify::DND_KEY, dnd);
        }
    });
    // the table fills the page down to its bottom padding
    let th = font_height(Font::Small);
    let height = ui.height_available() - (10 - th / 2) - th / 2;
    ui.section("Apps", height, |ui| {
        let head = ui.place(0, 0);
        let width = ui.width_available();
        let row_h = theme::TABLE_ROW_H; // the header as the board draws it, though the table is in a panel
        let text_y = head.y + (row_h - font_height(Font::Body)) / 2;
        let s = ui.canvas();
        s.text(Font::Body, head.x + theme::CELL_PAD, text_y, "App", theme::text2());
        s.text(Font::Body, head.x + width - SWITCH_COLUMN, text_y, "Banners", theme::text2());
        s.fill(head.x, head.y + row_h, width, theme::BORDER, theme::line());
        ui.spacer(row_h + theme::BORDER);
        // whole rows, as many as the panel has room for; the rest scroll
        // in the order of the names shown
        let mut apps = notify::known_apps();
        apps.sort_by_cached_key(title);
        let room = ((height - th / 2 - row_h - theme::BORDER - theme::PANEL_PAD_BOTTOM) / theme::ROW_H).max(0);
        let top = ui.place(0, 0);
        let first = ui.scroll_rows(Rect { x: top.x, y: top.y, w: width, h: room * theme::ROW_H }, theme::ROW_H, apps.len());
        for app in apps.iter().skip(first).take(room as usize) {
            let mut on = !notify::is_muted(app);
            let (r, used) = ui.switch_row(SWITCH_COLUMN, &mut on);
            if used {
                notify::set_muted(app, !on);
            }
            let name = title(app);
            let x = r.x + theme::CELL_PAD;
            let s = ui.canvas();
            appicon::draw(s, x, r.y + (r.h - theme::ICON_TILE) / 2, theme::ICON_TILE, appicon::builtin(&app.name).filter(|_| app.system), &app.name, &name);
            s.text(Font::Body, x + theme::ICON_TILE + theme::LABEL_GAP, r.y + (r.h - font_height(Font::Body)) / 2, &name, theme::fg());
        }
    });
}
