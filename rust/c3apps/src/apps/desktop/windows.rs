//! The desktop's windows: its own, at the bottom level, and the pastes' window ("Copying" or "Moving") while
//! a transfer of dropped files needs one. `ui::run_two` does this for a window with a title bar; this is the
//! same for a window the program made itself. The process lives while either is open or there is work, so a
//! transfer outlasts the desktop's window when the user signs out.

use super::{drag, Desk};
use meokit::{sys, ui, win};

/// While files are copied a window without input is drawn again this often, the desktop less often than the
/// progress: a frame costs time the copy could have had.
const DESKTOP_MS: u32 = 500;
const PROGRESS_MS: u32 = 250;

struct Shown {
    window: ui::Window,
    /// It has something to draw.
    due: bool,
    drawn_at: u32,
}

impl Shown {
    fn new(window: ui::Window) -> Shown {
        Shown { window, due: true, drawn_at: 0 }
    }

    /// Draw, if there is a reason to. False when the window is to close.
    fn turn(&mut self, working: bool, every: u32, f: &mut impl FnMut(&mut ui::Ui)) -> bool {
        let now = sys::now_ms();
        if !self.due && !(working && now.wrapping_sub(self.drawn_at) >= every) {
            return true;
        }
        (self.due, self.drawn_at) = (false, now);
        self.window.turn(f)
    }

    /// Take what the window has been told. False when it is gone.
    fn hear(&mut self) -> bool {
        if self.window.poll() {
            self.due = true;
            return self.window.handle();
        }
        self.due |= self.window.has_pending();
        true
    }
}

/// The second window as it was opened: its size, and whether it is a question of the desktop.
type Kind = ((i32, i32), bool);

/// Open, close or replace the second window. There is no resize call: another size is another window.
fn follow(side: &mut Option<(Shown, Kind)>, desk: &mut Desk, base: i32) {
    let wanted = desk.transfers.window();
    let question = desk.transfers.question();
    let kind = wanted.map(|(_, w, h)| ((w, h), question));
    if side.as_ref().map(|s| s.1) == kind {
        return;
    }
    let next = wanted.and_then(|(title, w, h)| {
        let id = win::create(&win::Opts { title, pos: None, size: (w, h), flags: 0 })?;
        if question {
            win::set_over(id, base);
        }
        Some((Shown::new(ui::Window::new(id, true)?), ((w, h), question)))
    });
    // the new window is there before the old one goes: a shutdown goes on as soon as no window is left.
    // With no window slot free the old one stays, and the next turn tries again.
    if next.is_some() || wanted.is_none() {
        if let Some((old, _)) = core::mem::replace(side, next) {
            old.window.close();
        }
    }
}

/// Run the desktop in its window `id` until that is gone and no transfer is left.
pub fn run(id: i32, mut desk: Desk) {
    let Some(window) = ui::Window::new(id, false) else { return };
    let mut main = Some(Shown::new(window));
    let mut side: Option<(Shown, Kind)> = None;
    loop {
        let working = desk.transfers.work();
        let done = desk.transfers.take_finished();
        if !done.is_empty() {
            drag::finished(&mut desk, done);
            if let Some(m) = main.as_mut() {
                m.window.invalidate();
                m.due = true;
            }
        }
        follow(&mut side, &mut desk, id);
        if main.as_mut().is_some_and(|m| !m.turn(working, DESKTOP_MS, &mut |ui| desk.frame(ui))) {
            if let Some(m) = main.take() {
                m.window.close();
            }
        }
        if side.as_mut().is_some_and(|s| !s.0.turn(working, PROGRESS_MS, &mut |ui| desk.transfers.draw(ui))) {
            if let Some((s, _)) = side.take() {
                s.window.close();
            }
        }
        if main.is_none() && side.is_none() {
            if !working && !desk.transfers.busy() {
                return;
            }
            sys::sleep_ms(1); // no window yet (a short transfer at sign-out): let others run
            continue;
        }
        // with work to do nothing is waited for
        if !working {
            let shown = main.iter().chain(side.iter().map(|s| &s.0));
            if !shown.clone().any(|s| s.due) {
                let wait = shown.clone().map(|s| s.window.wait_ms()).min().unwrap_or(0);
                let mut ids = [0; 2];
                let mut n = 0;
                for s in shown {
                    ids[n] = s.window.id();
                    n += 1;
                }
                win::wait_any(&ids[..n], wait);
            }
        }
        if main.as_mut().is_some_and(|m| !m.hear()) {
            if let Some(m) = main.take() {
                m.window.close();
            }
        }
        if side.as_mut().is_some_and(|s| !s.0.hear()) {
            if let Some((s, _)) = side.take() {
                s.window.close();
            }
        }
    }
}
