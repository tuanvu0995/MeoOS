//! Screen mode: the control bar in a small window at the bottom of the screen, the desktop usable around it.
//! The Options menu is a window of its own above the bar.

use super::controls::{menu_draw, menu_height, menu_hit, Action, Bar, BAR_GAP, BAR_H, MENU_W};
use super::{common, menus, Choices, Mode, Shot, Step, Window, EV_SCALE};
use alloc::vec::Vec;
use meokit::win;

pub fn run(choices: &mut Choices) -> Step {
    if choices.mode != Mode::Screen {
        return Step::Overlay;
    }
    let area = win::work_area();
    let layout = Bar::layout(choices.video);
    let (x, y) = (area.x + (area.w - layout.w) / 2, area.y + area.h - BAR_GAP - BAR_H);
    let Some(bar) = Window::open(x, y, layout.w, BAR_H, win::NO_CHIP | win::FLOATING) else { return Step::Quit };
    let mut menu: Option<Window> = None;
    let mut back = Vec::new();
    let mut menu_back = Vec::new();
    loop {
        menus::declare(bar.0, choices);
        bar.draw(&mut back, |s| layout.draw(s, 0, 0, choices, menu.is_some()));
        if let Some(m) = &menu {
            m.draw(&mut menu_back, |s| menu_draw(s, 0, 0, choices, false));
        }
        let mut ids = [bar.0, 0];
        let mut n = 1;
        if let Some(m) = &menu {
            ids[1] = m.0;
            n = 2;
        }
        if win::wait_any(&ids[..n], u32::MAX) < 0 {
            return Step::Quit;
        }
        let mut action = None;
        for (i, id) in ids[..n].iter().enumerate() {
            loop {
                let ev = match win::wait(*id, 0) {
                    Ok(Some(ev)) => ev,
                    Ok(None) => break,
                    Err(()) => return Step::Quit,
                };
                if let Some(step) = common(&ev) {
                    return step;
                }
                match ev.kind {
                    // another place on the screen, and the display server keeps the old pixels of so low a window
                    EV_SCALE => return Step::Bar,
                    win::EV_KEY if ev.down != 0 && ev.key == win::KEY_ESC => action = Some(Action::Close),
                    win::EV_KEY if ev.down != 0 && ev.key == win::KEY_ENTER => action = Some(Action::Capture),
                    win::EV_MOUSE_DOWN if ev.button == 1 => {
                        action = if i == 0 { layout.hit(ev.x, ev.y) } else { menu_hit(ev.x, ev.y) };
                    }
                    win::EV_MENU => action = menus::action(ev.key),
                    _ => {}
                }
            }
        }
        match action {
            Some(Action::Close) if menu.is_some() => menu = None,
            Some(Action::Close) => return Step::Quit,
            Some(Action::Capture) => return Step::Take(Shot::Screen),
            Some(Action::Options) => {
                menu = match menu {
                    Some(_) => None,
                    None => {
                        let mh = menu_height();
                        let mx = (x + layout.options.x + layout.options.w - MENU_W).max(area.x);
                        Window::open(mx, y - mh - 1, MENU_W, mh, win::NO_CHIP | win::POPUP)
                    }
                }
            }
            Some(Action::Mode(mode)) => {
                choices.mode = mode;
                choices.store();
                if mode != Mode::Screen {
                    return Step::Overlay;
                }
            }
            Some(Action::Video(video)) if video != choices.video => {
                choices.video = video;
                choices.store();
                return Step::Bar; // another width: a window of its own again
            }
            Some(Action::Video(_)) => {}
            Some(Action::Save(save)) => {
                choices.save = save;
                choices.store();
                menu = None;
            }
            Some(Action::Timer(t)) => {
                choices.timer = t;
                choices.store();
                menu = None;
            }
            None => {}
        }
    }
}
