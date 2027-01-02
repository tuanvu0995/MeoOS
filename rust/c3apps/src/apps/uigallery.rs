//! Developer sample, not an app for users (it is not in the launcher): every toolkit widget in one
//! window, to check the drawing against docs/ui/design-system.md in both themes. It is not in the normal
//! system image: build one with `make UI_GALLERY=1`. Start it from the shell with `uigallery`; `uigallery 2` shows the strips of a document window (sidebar, tabs, table, status
//! bar), `uigallery 3` a list, a panel and a meter.
use meokit::ui::{self, theme, Icon, ListItem, Ui, FILL};
use alloc::string::String;
use alloc::vec::Vec;

pub fn main(args: Vec<String>) {
    let page = args.get(1).map(|a| a.as_str()).unwrap_or("1");
    let (second, third) = (page == "2", page == "3");
    // page 4: a masked secret editor, for the check that nothing but asterisks is ever drawn
    let mut secret_note = meokit::editor::Editor::secret(256);
    secret_note.line_numbers = false;
    secret_note.set_masked(true);
    let mut shown = false;
    let mut seg = 1usize;
    let mut tab = 1usize;
    let (mut filled, mut empty, mut secret, mut bad) = (String::from("notes.md"), String::new(), String::from("secret12"), String::from("bad/name"));
    let mut choice = 0usize;
    let (mut off, mut on) = (false, true);
    let mut radio = 1usize;
    let mut level = 45;
    let mut swatch = 0usize;
    let mut row = Some(1usize);
    let mut sel = Some(1usize);
    let mut place = 1usize;
    ui::run("Gallery", 640, 400, |ui: &mut Ui| {
        if second {
            ui.edge_to_edge();
            ui.reserve_bottom(theme::STATUS_BAR_H);
            let places = [("#Places", theme::yellow(), Icon::None), ("Home", theme::yellow(), Icon::Folder), ("Documents", theme::yellow(), Icon::Folder), ("-", theme::yellow(), Icon::None), ("System", theme::teal(), Icon::System), ("Data", theme::teal(), Icon::System)];
            ui.columns(
                theme::FILES_SIDEBAR_W + theme::BORDER,
                |ui| {
                    ui.sidebar_tiles(&places, &mut place);
                },
                |ui| {
                    ui.tabs(&["One", "Two *", "Three"], &mut tab);
                    let cols = [("Name", FILL, false), ("Size", 10 * theme::CELL_W, true)];
                    let rows: Vec<Vec<String>> = [("src", "--"), ("main.rs", "12.8K"), ("a-file-with-a-very-long-name-that-does-not-fit.txt", "4.1K"), ("Makefile", "2.3K")].iter().map(|r| alloc::vec![String::from(r.0), String::from(r.1)]).collect();
                    let icons = [Icon::Folder, Icon::Text, Icon::Text, Icon::File];
                    ui.table_view(&cols, &rows, &icons, &mut sel, Some((0, false)), 4 * theme::TABLE_ROW_H + theme::HEAD_H + theme::BORDER);
                },
            );
            ui.status_bar_parts("7 items, 1 selected (4.1K)", "12.4G free", false);
            return;
        }
        if page == "4" {
            if ui.toggle("Show", &mut shown) {
                secret_note.set_masked(!shown);
            }
            ui.text_area(&mut secret_note, 160);
            return;
        }
        if third {
            let items = [ListItem::new(Icon::Folder, "Documents", "12"), ListItem::new(Icon::Text, "notes.md", "4.1K"), ListItem::new(Icon::Package, "backup.c3pkg", "38.2M"), ListItem::new(Icon::File, "one", ""), ListItem::new(Icon::File, "two", ""), ListItem::new(Icon::File, "three", "")];
            ui.list(&items, &mut row, 4 * theme::ROW_H + 2 * theme::BORDER);
            ui.group("Title", Ui::group_height(3), |ui| {
                ui.toggle("Label", &mut on);
                ui.value_row("Label", "value");
                ui.label_row("Channel", |ui| {
                    ui.dropdown(&["Stable", "Beta", "Nightly"], &mut choice);
                });
            });
            ui.meter("Memory", 32, "41 / 128 MB", theme::teal());
            ui.empty_state("This folder is empty");
            return;
        }
        ui.row(|ui| {
            ui.button("Button");
            ui.primary_button("Apply");
            ui.danger_button("Delete");
            ui.button_enabled("Button", false);
            ui.primary_button_enabled("Apply", false);
        });
        ui.row(|ui| {
            ui.icon_button(Icon::Back, true);
            ui.icon_button(Icon::Forward, true);
            ui.icon_button(Icon::Parent, false);
            ui.icon_button_toggled(Icon::Parent, true);
            ui.segmented(&["One", "Two", "Three"], &mut seg);
        });
        ui.row(|ui| {
            ui.search_field(&mut empty, "Search");
            ui.text_input_w(&mut filled, theme::SEARCH_W);
            ui.password_input(&mut secret);
        });
        ui.text_input_checked(&mut bad, "A name cannot contain /");
        ui.row(|ui| {
            ui.dropdown(&["Stable", "Beta", "Nightly"], &mut choice);
        });
        ui.row(|ui| {
            ui.checkbox("Option", &mut off);
            ui.checkbox("Option", &mut on);
            if ui.radio("Choice", radio == 0) {
                radio = 0;
            }
            if ui.radio("Choice", radio == 1) {
                radio = 1;
            }
        });
        ui.toggle("Switch off", &mut off);
        ui.toggle("Switch on", &mut on);
        ui.slider(&mut level);
        ui.swatches(&[theme::pink(), theme::blue(), theme::teal(), theme::green(), theme::yellow(), theme::red()], &mut swatch);
        ui.progress(60);
        ui.row(|ui| {
            ui.status_dot(theme::green(), "Ok");
            ui.status_dot(theme::yellow(), "Waiting");
            ui.status_dot(theme::red(), "Failed");
            ui.status_dot(theme::text2(), "Off");
            ui.badge("3", theme::accent());
            ui.badge("12", theme::red());
            ui.badge("new", theme::teal());
            ui.tag("arm64");
            ui.tag("signed");
        });
    });
}
