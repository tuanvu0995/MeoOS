//! The menus: the bar's, while the desktop has the focus, and the ones of a right click.

use super::actions::{self, New, Sort};
use super::{shortcuts, Desk, KEY_ICON_SIZE, KEY_SHOW_ICONS, KEY_SORT};
use crate::desktop::grid::IconSize;
use crate::desktop::shortcut::Target;
use meokit::settings;
use meokit::ui::{Icon, Menu, Ui};

/// A right click menu that is open.
pub struct Context {
    pub x: i32,
    pub y: i32,
    /// On an icon (the menu of the selection) or on the empty desktop.
    pub on_item: bool,
}

fn set_size(d: &mut Desk, size: i32) {
    settings::set_int(KEY_ICON_SIZE, size);
    d.read_settings();
}

fn toggle_icons(d: &mut Desk) {
    settings::set_bool(KEY_SHOW_ICONS, !d.show_icons);
    d.read_settings();
}

/// The bar's menus while no window has the keyboard: File and View. The bar has no submenus, so what the design
/// draws under "New" is in File itself.
pub fn bar(d: &mut Desk, ui: &mut Ui) {
    let sorted = settings::get_int(KEY_SORT, 0);
    let menus = [
        Menu::new("File")
            .item_hint("New folder", "Ctrl+Shift+N")
            .item("New shortcut...", "")
            .item("New text file", "")
            .item("New Markdown file", "")
            .sep()
            .item("Open in Terminal", ""),
        Menu::new("View")
            .check("Small icons", "", d.size == IconSize::Small)
            .check("Normal icons", "", d.size == IconSize::Normal)
            .check("Large icons", "", d.size == IconSize::Large)
            .sep()
            .check("Sort by name", "", sorted == 0)
            .check("Sort by type", "", sorted == 1)
            .check("Sort by size", "", sorted == 2)
            .sep()
            .check("Show icons", "", d.show_icons),
    ];
    ui.menubar("Desktop", &menus);
    if ui.menu_item("File/New folder") {
        actions::new_item(d, New::Folder);
    } else if ui.menu_item("File/New shortcut...") {
        d.ask = Some(super::dialogs::Ask::NewShortcut);
    } else if ui.menu_item("File/New text file") {
        actions::new_item(d, New::Text);
    } else if ui.menu_item("File/New Markdown file") {
        actions::new_item(d, New::Markdown);
    } else if ui.menu_item("File/Open in Terminal") {
        actions::open_terminal(d);
    } else if ui.menu_item("View/Small icons") {
        set_size(d, 0);
    } else if ui.menu_item("View/Normal icons") {
        set_size(d, 1);
    } else if ui.menu_item("View/Large icons") {
        set_size(d, 2);
    } else if ui.menu_item("View/Sort by name") {
        actions::sort(d, Sort::Name);
    } else if ui.menu_item("View/Sort by type") {
        actions::sort(d, Sort::Type);
    } else if ui.menu_item("View/Sort by size") {
        actions::sort(d, Sort::Size);
    } else if ui.menu_item("View/Show icons") {
        toggle_icons(d);
    } else {
        return;
    }
    ui.request_frame();
}

pub fn context(d: &mut Desk, ui: &mut Ui) {
    let Some(menu) = &d.menu else { return };
    let (x, y, on_item) = (menu.x, menu.y, menu.on_item);
    let size = d.size;
    let sorted = settings::get_int(KEY_SORT, 0);
    let tick = |on: bool, yes: &'static str, no: &'static str| if on { yes } else { no };
    let paste = if actions::can_paste() { "Paste\tCtrl+V" } else { "!Paste\tCtrl+V" };
    let one = d.sel.count() == 1;
    let trash = d.selected().iter().any(|i| i.kind == super::items::Kind::Trash);
    let target = d.selected().first().and_then(|i| i.target.clone()).filter(|_| one);
    // a '>' item has the '.' items that follow it as its submenu
    let items: &[&str] = &if !on_item {
        alloc::vec![
            ">View",
            tick(size == IconSize::Small, ".+Small icons", ".Small icons"),
            tick(size == IconSize::Normal, ".+Normal icons", ".Normal icons"),
            tick(size == IconSize::Large, ".+Large icons", ".Large icons"),
            ".-",
            tick(d.show_icons, ".+Show icons", ".Show icons"),
            ">Sort by",
            tick(sorted == 0, ".+Name", ".Name"),
            tick(sorted == 1, ".+Type", ".Type"),
            tick(sorted == 2, ".+Size", ".Size"),
            "-",
            paste,
            "Select all\tCtrl+A",
            "-",
            ">New",
            ".Folder\tCtrl+Shift+N",
            ".Shortcut...",
            ".-",
            ".Text file",
            ".Markdown file",
            "-",
            "Open in Terminal",
            "Change wallpaper...",
        ]
    } else if trash {
        alloc::vec!["Open\tEnter"]
    } else if let Some(target) = &target {
        let original = if matches!(target, Target::Path(_)) { "Show original" } else { "!Show original" };
        alloc::vec!["Open\tEnter", original, "-", "Rename\tF2", "-", "Move to Trash\tDel"]
    } else if one && d.selected().first().is_some_and(|i| i.icon == Icon::Picture) {
        alloc::vec![
            "Open\tEnter", "-", "Cut\tCtrl+X", "Copy\tCtrl+C", "Rename\tF2", "Create shortcut", "-", "Set as wallpaper", "-",
            "Move to Trash\tDel"
        ]
    } else if one {
        alloc::vec!["Open\tEnter", "-", "Cut\tCtrl+X", "Copy\tCtrl+C", "Rename\tF2", "Create shortcut", "-", "Move to Trash\tDel"]
    } else {
        alloc::vec!["Cut\tCtrl+X", "Copy\tCtrl+C", "-", "Move to Trash\tDel"]
    };
    let Some(choice) = ui.popup_menu(x, y, items) else { return };
    d.menu = None;
    ui.request_frame();
    let Some(row) = choice.and_then(|i| items.get(i)) else { return };
    let label = row.split('\t').next().unwrap_or("").trim_start_matches(['.', '+', '>']);
    match label {
        "Small icons" => set_size(d, 0),
        "Normal icons" => set_size(d, 1),
        "Large icons" => set_size(d, 2),
        "Show icons" => toggle_icons(d),
        "Name" => actions::sort(d, Sort::Name),
        "Type" => actions::sort(d, Sort::Type),
        "Size" => actions::sort(d, Sort::Size),
        "Paste" => actions::paste(d),
        "Select all" => d.sel.select_all(d.shown.len()),
        "Folder" => actions::new_item(d, New::Folder),
        "Shortcut..." => d.ask = Some(super::dialogs::Ask::NewShortcut),
        "Set as wallpaper" => {
            if let [i] = d.sel.indices()[..] {
                actions::set_as_wallpaper(d, i);
            }
        }
        "Show original" | "Create shortcut" => {
            if let [i] = d.sel.indices()[..] {
                if label == "Show original" {
                    shortcuts::show_original(d, i);
                } else {
                    shortcuts::create_for(d, i);
                }
            }
        }
        "Text file" => actions::new_item(d, New::Text),
        "Markdown file" => actions::new_item(d, New::Markdown),
        "Open in Terminal" => actions::open_terminal(d),
        "Change wallpaper..." => actions::wallpaper_settings(d),
        "Open" => {
            if let [i] = d.sel.indices()[..] {
                actions::open(d, i);
            }
        }
        "Cut" => actions::clip(d, true),
        "Copy" => actions::clip(d, false),
        "Rename" => d.start_rename(),
        "Move to Trash" => actions::to_trash(d),
        _ => {}
    }
}
