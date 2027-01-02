//! A developer sample of tabs in the title bar (`ui::run_with_title_tabs`, docs/graphics/gui.md), not part of the normal
//! system image: build one with `make UI_GALLERY=1`. `tabsdemo` opens three tabs, `tabsdemo 12` as many as
//! said (the fifth is loading), `tabsdemo own` draws the tabs with a shape of its own. What the widget reports is written in the window and printed, so that a test can read it. The button
//! enters full screen and Esc leaves it.

use alloc::format;
use alloc::string::{String, ToString};
use alloc::vec::Vec;
use meokit::gfx::{Font, Surface};
use meokit::ui::{self, theme, Tab, TabLook, TabPicture, TabSound, TabsEvent, TitleTabs};

const NAMES: [&str; 6] = ["Weather", "Growing herbs indoors", "Docs", "Morning mix", "News today", "Source tree"];
const ICONS: [&str; 6] = ["grid", "list", "note", "play", "files", "term"];

/// A coloured picture of a page's own (`TabPicture::Pixels`), as a browser has them: a filled square with round
/// corners and a light dot.
fn page_picture(color: u32) -> [u32; 144] {
    core::array::from_fn(|i| {
        let (x, y) = (i as i32 % 12, i as i32 / 12);
        let corner = (x == 0 || x == 11) && (y == 0 || y == 11);
        let (dx, dy) = (2 * x - 11, 2 * y - 11);
        match () {
            () if corner => 0,
            () if dx * dx + dy * dy <= 20 => 0xFFF5_F5F5,
            () => color,
        }
    })
}

struct Page {
    name: String,
    icon: &'static str,
    sound: TabSound,
    loading: bool,
}

fn page(n: usize) -> Page {
    let sound = if n % NAMES.len() == 3 { TabSound::Playing } else { TabSound::Silent };
    Page { name: NAMES[n % NAMES.len()].to_string(), icon: ICONS[n % ICONS.len()], sound, loading: n % NAMES.len() == 4 }
}

/// A tab of another shape: a rounded box with the title after a mark, to show what `Ui::title_tabs_with` allows.
fn own_shape(surf: &mut Surface, look: &TabLook) {
    let (a, c) = (look.area, look.colors);
    let fill = if look.active { c.accent } else if look.pressed { c.line } else if look.hover { c.hover } else { c.window };
    surf.rrect(a.x + 2, 3, a.w - 4, 20, theme::RADIUS, fill);
    let ink = if look.active { theme::on_accent() } else { c.text };
    surf.clip(a.x + 2, 0, a.w - 4, a.h);
    surf.text(Font::Small, a.x + 10, 5, &format!("* {}", look.title), ink);
    surf.clip_reset();
}

pub fn main(args: Vec<String>) {
    let own = args.get(1).is_some_and(|a| a == "own");
    let count = args.get(1).and_then(|a| a.parse().ok()).unwrap_or(3usize).clamp(1, ui::MAX_TABS);
    let mut pages: Vec<Page> = (0..count).map(page).collect();
    let (mut active, mut made) = (0usize, count);
    let mut strip = TitleTabs::default();
    let mut last = String::from("ready");
    // two of the sample's pages have a picture of their own
    let (green, pink) = (page_picture(0xFF6F_A35A), page_picture(0xFFC0_6C9C));
    ui::run_with_title_tabs("Tabs", 720, 260, move |ui| {
        let tabs: Vec<Tab> = pages
            .iter()
            .map(|p| {
                let picture = match p.name.as_str() {
                    "Growing herbs indoors" => TabPicture::Pixels(&green),
                    "Docs" => TabPicture::Pixels(&pink),
                    _ => TabPicture::Icon(p.icon),
                };
                Tab { sound: p.sound, loading: p.loading, picture, ..Tab::new(&p.name) }
            })
            .collect();
        let event = if own {
            ui.title_tabs_with(&mut strip, &tabs, active, &mut own_shape)
        } else {
            ui.title_tabs(&mut strip, &tabs, active)
        };
        drop(tabs);
        match event {
            TabsEvent::Select(i) => active = i,
            TabsEvent::Close(i) if pages.len() > 1 => {
                pages.remove(i);
                if active > i || active == pages.len() {
                    active -= 1;
                }
            }
            TabsEvent::New if pages.len() < ui::MAX_TABS => {
                pages.push(page(made));
                made += 1;
                active = pages.len() - 1;
            }
            TabsEvent::Mute(i) => {
                pages[i].sound = if pages[i].sound == TabSound::Muted { TabSound::Playing } else { TabSound::Muted };
            }
            TabsEvent::Move { from, to } => {
                let moved = pages.remove(from);
                pages.insert(to, moved);
                active = to;
            }
            _ => {}
        }
        if event != TabsEvent::None {
            last = format!("{event:?} active={active} tabs={}", pages.len());
            meokit::sys::print(&format!("tabsdemo: {last}\n"));
        }
        ui.label(&pages[active].name);
        ui.label(&last);
        if ui.button("Full screen") {
            ui.set_fullscreen(true);
        }
        if ui.key_pressed().is_some_and(|k| k.code == ui::key::ESC) {
            ui.set_fullscreen(false);
        }
    });
}
