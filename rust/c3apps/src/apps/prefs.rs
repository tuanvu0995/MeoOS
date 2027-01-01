//! System Settings: a sidebar of pages and the chosen page. Every control changes a real setting (see
//! include/settings.h) or a real system property, and takes effect at once; only setting the clock and
//! installing an update wait for their button. Each page is a module in prefs/ (Privacy and Software Update
//! are privacy.rs and prefs_update.rs).
mod about;
mod about_rules;
mod appearance;
mod battery;
mod bluetooth;
mod display;
mod display_rules;
mod datetime;
mod firewall;
mod general;
mod keyboard;
mod mouse;
mod mouse_rules;
mod network;
mod notifications;
mod services;
mod shortcut_rules;
mod sharing;
mod sound;
mod storage;
mod own_picture;
mod users;
mod wifi;

use super::{prefs_update, privacy};
use meokit::gfx::{font_height, Color, Font};
use meokit::theme_tokens as tokens;
use meokit::ui::{self, theme, Ui};
use alloc::string::String;
use alloc::vec::Vec;

#[derive(Clone, Copy, PartialEq)]
enum Page {
    General,
    Appearance,
    Display,
    Sound,
    Battery,
    Keyboard,
    Mouse,
    Network,
    Wifi,
    Bluetooth,
    Sharing,
    Firewall,
    Notifications,
    DateTime,
    Privacy,
    Services,
    Users,
    Storage,
    Updates,
    About,
}

/// The pages in the order of the sidebar: name, icon on the tile, group (a line separates two groups).
const PAGES: [(Page, &str, &str, u8); 20] = [
    (Page::General, "General", "gear", 0),
    (Page::Appearance, "Appearance", "edit", 0),
    (Page::Display, "Display", "screen", 0),
    (Page::Sound, "Sound", "spk2", 0),
    (Page::Battery, "Battery", "power", 0),
    (Page::Network, "Network", "net", 1),
    (Page::Wifi, "Wi-Fi", "wifi", 1),
    (Page::Bluetooth, "Bluetooth", "bt", 1),
    (Page::Sharing, "Sharing", "share", 1),
    (Page::Firewall, "Firewall", "wall", 1),
    (Page::Notifications, "Notifications", "bell", 2),
    (Page::Keyboard, "Keyboard", "term", 2),
    (Page::Mouse, "Mouse", "mouse", 2),
    (Page::DateTime, "Date & Time", "chart", 2),
    (Page::Privacy, "Privacy", "key", 3),
    (Page::Services, "Services", "repeat", 3),
    (Page::Users, "Users", "logo", 3),
    (Page::Storage, "Storage", "files", 4),
    (Page::Updates, "Updates", "up", 4),
    (Page::About, "About", "logo", 4),
];

/// Entries of the unfiltered sidebar: the pages and a separator between each two groups.
const ENTRIES: usize = PAGES.len() + PAGES[PAGES.len() - 1].3 as usize;

/// Margin of the search field from the sides of the sidebar, its distance from the top and from the list.
const SEARCH_MARGIN: i32 = theme::SP4;
const SEARCH_TOP: i32 = 4;
const SEARCH_GAP: i32 = 4;

fn tile_color(page: Page) -> Color {
    match page {
        Page::General | Page::DateTime | Page::Wifi => theme::blue(),
        Page::Appearance | Page::Users => theme::pink(),
        Page::Network | Page::Privacy | Page::Updates => theme::green(),
        Page::Notifications => theme::red(),
        Page::Battery => theme::green(),
        Page::Sound | Page::Keyboard | Page::Mouse | Page::Storage | Page::Firewall => theme::yellow(),
        Page::About | Page::Services | Page::Sharing | Page::Display | Page::Bluetooth => theme::teal(),
    }
}

/// What the pages keep between frames.
struct State {
    general: general::State,
    appearance: appearance::State,
    datetime: datetime::State,
    users: users::State,
    notifications: notifications::State,
    sound: sound::State,
    keyboard: keyboard::State,
    wifi: wifi::State,
    privacy: privacy::State,
    services: services::State,
    firewall: firewall::State,
    sharing: sharing::State,
    bluetooth: bluetooth::State,
    update: prefs_update::Page,
    about: about::State,
}

/// The search field and the list of pages. A search narrows the list and opens its first match when the
/// open page is not among them.
fn sidebar(ui: &mut Ui, search: &mut String, page: &mut Page) {
    let width = theme::SIDEBAR_W + theme::BORDER;
    let height = ui.height_available();
    let s = ui.canvas();
    s.fill(0, 0, width, height, theme::bar_bg());
    s.fill(width - theme::BORDER, 0, theme::BORDER, height, theme::line());

    ui.spacer(SEARCH_TOP);
    ui.columns(SEARCH_MARGIN, |_| {}, |ui| {
        ui.text_input_w(search, theme::SIDEBAR_W - 2 * SEARCH_MARGIN);
    });
    if search.is_empty() {
        let y = SEARCH_TOP + (theme::CTRL_H - font_height(Font::Small)) / 2;
        let x = SEARCH_MARGIN + theme::BORDER + theme::CELL_PAD;
        ui.canvas().text(Font::Small, x, y, "Search settings", theme::text2());
    }
    ui.spacer(SEARCH_GAP);

    let wanted = search.to_ascii_lowercase();
    let mut items: Vec<(&str, Color, &str)> = Vec::new();
    let mut shown: Vec<Option<Page>> = Vec::new();
    let mut group = None;
    for (p, name, icon, g) in PAGES {
        if !name.to_ascii_lowercase().contains(wanted.as_str()) || p == Page::Bluetooth && !bluetooth::present()
            || p == Page::Battery && !battery::present() {
            continue;
        }
        if group.is_some_and(|last| last != g) {
            items.push(("-", theme::line(), ""));
            shown.push(None);
        }
        group = Some(g);
        items.push((name, tile_color(p), icon));
        shown.push(Some(p));
    }
    // the widgets of the page keep their ids however many entries the search leaves
    ui.id_skip((ENTRIES - items.len()) as u32);
    if items.is_empty() {
        return;
    }
    let mut selected = shown.iter().position(|p| *p == Some(*page)).unwrap_or(0);
    ui.sidebar_glyphs(&items, &mut selected);
    if let Some(p) = shown.get(selected).copied().flatten() {
        *page = p;
    }
}

fn draw_page(ui: &mut Ui, page: Page, st: &mut State) {
    // pages that show what changes without input: clock, up time, interfaces, apps, disk, an installation
    if matches!(page, Page::Battery | Page::Network | Page::Wifi | Page::Sharing | Page::Firewall | Page::Notifications | Page::DateTime | Page::Privacy | Page::Services | Page::Storage | Page::Updates | Page::About) {
        ui.request_frame_in(500);
    }
    if !matches!(page, Page::Appearance) {
        st.appearance.leave();
    }
    if !matches!(page, Page::Keyboard) {
        st.keyboard.leave();
    }
    if !matches!(page, Page::Sound) {
        st.sound.leave();
    }
    if !matches!(page, Page::Bluetooth) {
        st.bluetooth.leave();
    }
    if !matches!(page, Page::About) {
        st.about.leave();
    }
    match page {
        Page::General => general::page(ui, &mut st.general),
        Page::Appearance => appearance::page(ui, &mut st.appearance),
        Page::Display => display::page(ui),
        Page::Sound => sound::page(ui, &mut st.sound),
        Page::Battery => battery::page(ui),
        Page::Keyboard => keyboard::page(ui, &mut st.keyboard),
        Page::Mouse => mouse::page(ui),
        Page::Network => network::page(ui),
        Page::Wifi => wifi::page(ui, &mut st.wifi),
        Page::Bluetooth => bluetooth::page(ui, &mut st.bluetooth),
        Page::Sharing => sharing::page(ui, &mut st.sharing),
        Page::Firewall => firewall::page(ui, &mut st.firewall),
        Page::Notifications => notifications::page(ui, &mut st.notifications),
        Page::DateTime => datetime::page(ui, &mut st.datetime),
        Page::Privacy => privacy::pane(ui, &mut st.privacy),
        Page::Services => services::page(ui, &mut st.services),
        Page::Users => users::page(ui, &mut st.users),
        Page::Storage => storage::page(ui),
        Page::Updates => st.update.draw(ui),
        Page::About => about::page(ui, &mut st.about),
    }
}

/// The names of the pages, in the order of the sidebar: what quick search lists.
pub fn page_names() -> impl Iterator<Item = &'static str> {
    PAGES.iter().map(|p| p.1)
}

/// "prefs network" opens Network: the start of a page name is enough.
fn page_named(a: &str) -> Option<Page> {
    let start = |name: &str| name.len() >= a.len() && name.as_bytes()[..a.len()].eq_ignore_ascii_case(a.as_bytes());
    PAGES.iter().find(|p| start(p.1)).map(|p| p.0)
}

pub fn main(args: Vec<String>) {
    // no window: decode the images that the Users page asks about (prefs/own_picture.rs)
    if args.get(1).is_some_and(|a| a == "--previews") {
        thumbs::server::serve(&mut thumbs_helper::Stdio::open(), thumbs_helper::unzip);
        return;
    }
    let mut page = Page::General;
    if let Some(p) = args.get(1).and_then(|a| page_named(a)) {
        page = p;
    }
    let mut privacy_state = privacy::State::default();
    if page == Page::Privacy {
        privacy_state.select(args.get(2));
    }
    let mut search = String::new();
    let mut st = State {
        general: general::State::new(),
        keyboard: keyboard::State::default(),
        appearance: appearance::State::default(),
        datetime: datetime::State::new(),
        users: users::State::new(),
        notifications: notifications::State::default(),
        sound: sound::State::default(),
        wifi: wifi::State::default(),
        privacy: privacy_state,
        services: services::State::default(),
        firewall: firewall::State::default(),
        sharing: sharing::State::default(),
        bluetooth: bluetooth::State::default(),
        update: prefs_update::Page::new(),
        about: about::State::default(),
    };

    // the design's window is SETTINGS_W x SETTINGS_H as drawn: the display server adds the title bar with the
    // line under it and the borders above and below to the height asked for
    let height = tokens::DS_SETTINGS_H - tokens::DS_TITLE_H - 2 * theme::BORDER;
    ui::run("System Settings", tokens::DS_SETTINGS_W, height, |ui| {
        ui.min_size(560, 320); // narrower or lower, the layout does not fit
        if ui.ctrl_key('w') {
            ui.request_close();
        }
        let shown = page;
        // a second launch: a page, and for Privacy the app to show (the privacy signs of the top bar)
        if let Some(args) = ui.open_requested_args() {
            if let Some(p) = args.first().and_then(|a| page_named(a)) {
                page = p;
                if p == Page::Privacy {
                    st.privacy.select(args.get(1));
                }
            }
        }
        // the sidebar reaches the window's edges; the page beside it has the normal margins and gaps, and scrolls
        // from the sidebar to the window's right edge when it is taller than the window
        let sidebar_w = theme::SIDEBAR_W + theme::BORDER;
        ui.edge_to_edge();
        ui.columns(
            sidebar_w,
            |ui| sidebar(ui, &mut search, &mut page),
            |ui| {
                // every page keeps its own scroll position: one scroll area id each, before the ids of the pages
                let at = shown as u32;
                ui.id_skip(at);
                ui.scroll_area(ui::FILL, |ui| {
                    ui.id_skip(PAGES.len() as u32 - 1 - at);
                    ui.padded();
                    // `columns` leaves SP4 between its two sides, after the padding already there
                    ui.columns(sidebar_w - theme::SP4, |_| {}, |ui| draw_page(ui, shown, &mut st));
                    ui.spacer(theme::PAD_Y); // the bottom margin, under the content scrolled to its end
                });
            },
        );
        if page != shown {
            st.datetime.leave();
            ui.request_frame();
        }
        general::overlay(ui, &mut st.general);
        users::overlay(ui, &mut st.users);
        firewall::overlay(ui, &mut st.firewall);
        wifi::overlay(ui, &mut st.wifi);
        sharing::overlay(ui, &mut st.sharing);
        bluetooth::overlay(ui, &mut st.bluetooth);
        st.update.overlay(ui);
    });
}
