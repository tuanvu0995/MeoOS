//! The player's window: input, what is decoded between two frames, and the order in which everything is drawn.
//!
//! `ui::run` calls `View::frame` once to handle the input and, when that looks different, once more to draw. A new
//! picture must reach the screen before the next packet is decoded, so nothing is decoded from the moment a picture is
//! chosen until its frame is out (`fresh`).
//!
//! The first frame shows an empty window with its title. Before the second the process gives up its rights, and only
//! then is the file read.

use crate::film::{self, Film};
use crate::menu::{self, Event};
use crate::picture::{self, Screen};
use crate::player::{self, Addon, Link, Setup};
use crate::speaker::Early;
use crate::{bar, player::escape_attempts};
use meokit::fs::File;
use meokit::gfx::rgb;
use meokit::sys::{self, now_ms};
use meokit::ui::{self, key, theme, Menu, Rect, Ui};
use meokit::win;
use video_core::wire::{Failure, FromFront, FromPlayer, Pacing};
use video_core::{volume, Choice, Volume};

/// The smallest window with a film: the bar needs room.
pub const SMALLEST: (i32, i32) = (320, 180);
/// The strip of a window under its frame line: columns at both sides, rows at the bottom.
pub const EDGE: i32 = theme::BORDER;
/// What the top bar, a title bar and some air take from the height of the screen, and from its width.
pub const AROUND: (i32, i32) = (16, 80);
/// The bar hides this long after the pointer last moved.
const HIDE_MS: u32 = 2_000;
/// Longest time to decode before the window looks at its input again; one picture can take longer.
const SLICE_MS: u32 = 12;
/// `Pacing::Shown`: a picture is taken as shown after this long without the display server saying so.
const SHOWN_LIMIT_MS: u32 = 50;
const JUMP: i64 = 5_000_000;
const F11: u32 = key::F1 + 10;

/// While a film plays its front part is told this often where it is.
const REPORT_MS: u32 = 10_000;

/// How often the pipe is looked at while an answer of the front part is awaited.
const ANSWER_MS: u32 = 100;

struct View {
    /// `video --bench`, and whether the window has covered the screen.
    bench: Option<Pacing>,
    full_seen: bool,
    /// When the picture was chosen (for `Pacing::Shown`).
    fresh_ms: u32,
    film: Option<Film>,
    /// The file, the loudspeaker and the add-on's ends until the film is opened.
    unopened: Option<(File, Early, Addon)>,
    /// Where to start it, in milliseconds.
    start_ms: u32,
    link: Link,
    /// The process was started to try its restriction.
    check: bool,
    screen: Screen,
    /// The size of the screen, asked before the rights go.
    screen_w: i32,
    /// The time for the player, and the system time it was last counted from.
    real: i64,
    last_ms: u32,
    /// `frames_shown` when the picture changed: its frame is not out yet.
    fresh: Option<u32>,
    pointer: (i32, i32),
    moved_ms: u32,
    menu: bool,
    /// The slider is held: the time under the pointer, and whether the film played before.
    drag: Option<(i64, bool)>,
    volume: Volume,
    /// The volume as the front part knows it.
    reported: Volume,
    /// The volume slider is held.
    turning: bool,
    /// There is sound to hand over right away.
    hungry: bool,
    /// The front part was asked for a file.
    asking: bool,
    /// This window's number, and whether the front part was last told that a film plays in it on screen.
    window: i32,
    playing_told: bool,
    /// The film played at the last frame, and when the front part was last told where it is.
    was_playing: bool,
    reported_ms: u32,
    /// The pointer was hidden with the bar.
    pointer_hidden: bool,
    /// The last click on the picture paused or played: a second one at once takes that back.
    clicked: bool,
}

pub fn run(setup: Setup, file: File, speaker: Early, addon: Addon, link: Link, check: bool) {
    let start = now_ms();
    let mut view = View {
        bench: setup.bench,
        full_seen: false,
        fresh_ms: start,
        film: None,
        unopened: Some((file, speaker, addon)),
        start_ms: setup.start_ms,
        link,
        check,
        screen: Screen::default(),
        screen_w: win::screen_size().0,
        real: 0,
        last_ms: start,
        fresh: None,
        pointer: (-1, -1),
        moved_ms: start,
        menu: false,
        drag: None,
        volume: setup.volume,
        reported: setup.volume,
        turning: false,
        hungry: false,
        asking: false,
        window: 0,
        playing_told: false,
        was_playing: false,
        reported_ms: start,
        pointer_hidden: false,
        clicked: false,
    };
    ui::run(&setup.name, setup.size.0, setup.size.1, |ui| view.frame(ui));
    let report = view.film.as_ref().map(|f| &f.player);
    let report = report.map(|p| FromPlayer::Stats {
        shown: p.shown_count,
        dropped: p.dropped_count,
        sound: p.has_sound(),
        underruns: p.underruns(),
        full: view.full_seen,
    });
    view.report_position();
    // closing the film stops its sound at once, before anything else is done
    view.film = None;
    view.report_volume();
    if let Some(stats) = report {
        view.link.send(stats);
    }
}

impl View {
    fn frame(&mut self, ui: &mut Ui) {
        self.count_time();
        // the same list in every frame: a restricted player cannot send another one
        ui.menubar("Video", &menus());
        ui.edge_to_edge();
        if self.unopened.is_some() {
            // the window, its title and its menus must be out before the rights go
            let (w, h) = (ui.w, ui.h);
            ui.canvas().fill(0, 0, w, h, rgb(0, 0, 0));
            if ui.frames_shown() == 0 {
                return ui.request_frame();
            }
            self.open(ui);
        }
        self.listen(ui);
        if self.film.is_none() {
            return;
        }
        let keys = !ui.modal_open();
        if keys {
            ui.grab_keyboard();
        }
        if keys {
            self.menu_choice(ui);
        }
        if keys && ui.ctrl_key('w') {
            ui.request_close();
        }
        self.film_frame(ui, keys);
        self.tell_position();
        // after all that may pause, play or end the film: a paused one may get no other frame
        self.window = ui.window_id();
        let playing = !ui.minimized() && self.film.as_ref().is_some_and(|f| f.player.is_playing());
        self.tell_playing(playing);
        // a paused film asks for no frames by itself; the front part waits until all it sends is taken
        if self.asking || self.link.is_receiving() {
            ui.request_frame_in(ANSWER_MS);
        }
    }

    /// What was chosen in the window's menus, or by the one shortcut among them, Ctrl+O.
    fn menu_choice(&mut self, ui: &mut Ui) {
        if ui.menu_item("File/Open...") && !self.asking {
            self.ask(FromPlayer::OpenFilm);
        }
        if ui.menu_item("File/Open subtitles...") && !self.asking {
            self.ask(FromPlayer::OpenSubtitles);
        }
        if ui.menu_item("Playback/Play or pause") {
            self.toggle();
        }
        if ui.menu_item("Playback/Back 5 seconds") {
            self.jump(ui, -JUMP);
        }
        if ui.menu_item("Playback/Forward 5 seconds") {
            self.jump(ui, JUMP);
        }
        let audible = self.film.as_ref().is_some_and(|f| f.player.has_sound() && !f.player.silent());
        if ui.menu_item("Playback/Mute or unmute") && audible {
            let mut volume = self.volume;
            volume.toggle_mute();
            self.set_volume(volume);
            self.report_volume();
        }
        if ui.menu_item("View/Full screen") {
            toggle_fullscreen(ui);
        }
    }

    /// Give up the rights, then read the film.
    fn open(&mut self, ui: &mut Ui) {
        let Some((file, speaker, addon)) = self.unopened.take() else { return };
        if !player::restrict() {
            self.link.send(FromPlayer::Failed(Failure::NotRestricted));
            return ui.request_close();
        }
        if self.check {
            sys::exit(escape_attempts());
        }
        match film::open(file, speaker, addon, &mut self.link) {
            Ok(mut film) => {
                film.player.set_volume(self.volume.shown());
                self.count_time();
                if self.start_ms > 0 {
                    film.player.seek(i64::from(self.start_ms) * 1000, true, self.real);
                }
                film.player.play(self.real);
                self.film = Some(film);
                self.screen.stale = true;
                // a film must not tear; without the buffer the toolkit draws as before
                if self.bench != Some(Pacing::Clock) {
                    ui.double_buffer();
                }
                self.link.send(FromPlayer::Ready);
            }
            Err(failure) => {
                self.link.send(FromPlayer::Failed(failure));
                ui.request_close();
            }
        }
    }

    /// Take what the front part sent.
    fn listen(&mut self, ui: &mut Ui) {
        while let Some(message) = self.link.receive() {
            match message {
                FromFront::Subtitles { name, content } => {
                    let taken = self.film.as_mut().is_some_and(|f| f.player.subtitles.add_file(&name, &content));
                    self.asking &= !taken;
                    self.link.send(FromPlayer::Subtitles(taken));
                }
                FromFront::Cancel => self.asking = false,
                FromFront::Quit => ui.request_close(),
            }
        }
        // without the front part nothing can be opened or stored, so there is no point in going on
        if self.link.closed {
            ui.request_close();
        }
    }

    /// Ask the front part for a file.
    fn ask(&mut self, what: FromPlayer) {
        self.menu = false;
        self.asking = true;
        if let Some(film) = &mut self.film {
            film.player.pause(self.real);
        }
        // before the request: the front part reads nothing more while its Open window is up
        self.tell_playing(false);
        self.link.send(what);
    }

    /// The front part holds off the idle lock while this is on. Sent when it changes; the kernel drops the hold of a
    /// minimised window by itself, so a restored one is told again.
    fn tell_playing(&mut self, on: bool) {
        if on != self.playing_told {
            self.playing_told = on;
            self.link.send(FromPlayer::Playing { window: self.window, on });
        }
    }

    /// Tell the front part where the film is, when it stops and now and then while it plays.
    fn tell_position(&mut self) {
        let playing = self.film.as_ref().is_some_and(|f| f.player.is_playing());
        let stopped = self.was_playing && !playing;
        self.was_playing = playing;
        // not while the slider is held: the film only stands still under it
        let due = playing && self.last_ms.wrapping_sub(self.reported_ms) >= REPORT_MS;
        if (stopped && self.drag.is_none()) || due {
            self.report_position();
        }
    }

    fn report_position(&mut self) {
        let Some(film) = &self.film else { return };
        let ms = |us: i64| u32::try_from(us / 1000).unwrap_or(u32::MAX);
        let position = FromPlayer::Position {
            at_ms: ms(film.player.position(self.real)),
            total_ms: ms(film.player.duration()),
        };
        self.reported_ms = self.last_ms;
        self.link.send(position);
    }

    fn report_volume(&mut self) {
        if self.volume != self.reported {
            self.reported = self.volume;
            let (level, muted) = self.volume.parts();
            self.link.send(FromPlayer::Volume { level, muted });
        }
    }

    /// Milliseconds of the system as microseconds that never go back.
    fn count_time(&mut self) {
        let now = now_ms();
        self.real += i64::from(now.wrapping_sub(self.last_ms)) * 1000;
        self.last_ms = now;
    }

    fn film_frame(&mut self, ui: &mut Ui, keys: bool) {
        if keys {
            self.keyboard(ui);
        }
        let hidden = ui.minimized();
        self.advance(ui, hidden);
        self.full_seen |= ui.is_fullscreen();
        // a measurement ends with the film
        if self.bench.is_some() {
            let ended = self.film.as_ref().is_some_and(|f| {
                !f.player.is_playing() && f.player.position(self.real) >= f.player.duration()
            });
            if ended {
                ui.request_close();
            }
        }
        let now = ui.now;
        if ui.mouse != self.pointer {
            self.pointer = ui.mouse;
            self.moved_ms = now;
        }
        // nobody sees a minimised window: the sound goes on, pictures are not converted or drawn
        if hidden {
            self.screen.stale = true;
            return self.plan(ui);
        }
        let full = ui.is_fullscreen();
        let Some(film) = &mut self.film else { return };
        let player = &mut film.player;
        // the last row of a film of the window's size lies under the frame line, as its first and last columns would
        let framed = ui.w < self.screen_w;
        let area = Rect { x: 0, y: 0, w: ui.w, h: ui.h + if framed { EDGE } else { 0 } };
        self.screen.draw(ui.canvas(), area, player.frame(), player.size(), player.rotation());

        let idle = now.wrapping_sub(self.moved_ms);
        let held = self.drag.is_some() || self.turning;
        let bar_shown = !player.is_playing() || idle < HIDE_MS || self.menu || held;
        let bottom = ui.h - if bar_shown { bar::HEIGHT } else { 0 };
        let position = self.drag.map_or_else(|| player.position(self.real), |d| d.0);
        let width = ui.w;
        // full screen: at a fixed height, whether the bar is there or not
        let bottom_of_text = if full { ui.h } else { bottom };
        picture::subtitle(ui.canvas(), &player.subtitles.lines(position), width, bottom_of_text, full);
        // the pointer goes with the bar; the next movement brings both back
        if full && !bar_shown && !self.pointer_hidden {
            ui.hide_pointer();
        }
        self.pointer_hidden = full && !bar_shown;

        // the menu takes the pointer from everything under it; its press must not pause the film
        let was_open = self.menu;
        if !was_open {
            let pointer = ui.pointer_area(Rect { x: 0, y: 0, w: ui.w, h: bottom });
            if pointer.released && pointer.over {
                self.click_picture(ui);
            }
        } else {
            ui.id_skip(1);
        }
        if bar_shown {
            self.controls(ui, position, was_open, full);
            if self.film.as_ref().is_some_and(|f| f.player.is_playing()) && !self.menu && self.drag.is_none() {
                ui.request_frame_in(HIDE_MS.saturating_sub(idle).max(1));
            }
        }
        self.plan(ui);
    }

    /// A click pauses or plays; a double click is for full screen and leaves the film as it was.
    fn click_picture(&mut self, ui: &mut Ui) {
        if ui.click_count() < 2 {
            self.toggle();
            self.clicked = true;
            return;
        }
        if core::mem::take(&mut self.clicked) {
            self.toggle();
        }
        toggle_fullscreen(ui);
    }

    fn controls(&mut self, ui: &mut Ui, position: i64, menu: bool, full: bool) {
        let Some(film) = &mut self.film else { return };
        let state = bar::State {
            playing: self.drag.map_or(film.player.is_playing(), |d| d.1),
            position,
            duration: film.player.duration(),
            subtitles: film.player.subtitles.choice != Choice::Off,
            volume: film.player.has_sound().then(|| self.volume.shown()),
            silent: film.player.silent(),
            full,
        };
        let input = bar::show(ui, &state);
        if menu {
            match menu::show(ui, &film.player.subtitles, input.button_end, ui.h - bar::HEIGHT) {
                Event::None => {}
                Event::Dismiss => self.menu = false,
                Event::Choose(choice) => {
                    film.player.subtitles.choice = choice;
                    self.menu = false;
                }
                Event::OpenFile => self.ask(FromPlayer::OpenSubtitles),
            }
            return;
        }
        if input.play {
            self.toggle();
        }
        if input.subtitles {
            self.menu = true;
        }
        if input.full {
            toggle_fullscreen(ui);
        }
        self.slide(&input);
        self.turning = input.volume.is_some();
        let mut volume = self.volume;
        if input.mute {
            volume.toggle_mute();
        }
        if let Some(percent) = input.volume {
            volume.set(percent);
        }
        self.set_volume(volume);
        if !self.turning {
            self.report_volume();
        }
    }

    fn set_volume(&mut self, volume: Volume) {
        if volume == self.volume {
            return;
        }
        self.volume = volume;
        if let Some(film) = &mut self.film {
            film.player.set_volume(volume.shown());
        }
    }

    /// Dragging the slider shows key frames, which is quick; letting go shows the exact place.
    fn slide(&mut self, input: &bar::Input) {
        let Some(film) = &mut self.film else { return };
        let player = &mut film.player;
        if input.slider.pressed {
            self.drag = Some((-1, player.is_playing()));
            player.pause(self.real);
        }
        let Some((at, playing)) = self.drag else {
            return;
        };
        if input.slider.held {
            if at != input.at && !player.is_seeking() {
                player.seek(input.at, false, self.real);
            }
            self.drag = Some((input.at, playing));
        } else {
            player.seek(if input.slider.released { input.at } else { at }, true, self.real);
            if playing {
                player.play(self.real);
            }
            self.drag = None;
        }
    }

    fn toggle(&mut self) {
        let Some(film) = &mut self.film else { return };
        if film.player.is_playing() {
            film.player.pause(self.real);
        } else {
            film.player.play(self.real);
        }
    }

    fn keyboard(&mut self, ui: &mut Ui) {
        match ui.char_typed() {
            Some(' ') => self.toggle(),
            Some('f' | 'F') => toggle_fullscreen(ui),
            _ => {}
        }
        let Some(k) = ui.key_pressed().filter(|k| k.plain()) else {
            return;
        };
        let jump = match k.code {
            key::LEFT => -JUMP,
            key::RIGHT => JUMP,
            key::UP | key::DOWN => {
                if self.film.as_ref().is_some_and(|f| f.player.has_sound() && !f.player.silent()) {
                    let mut volume = self.volume;
                    volume.step(if k.code == key::UP { volume::STEP } else { -volume::STEP });
                    self.set_volume(volume);
                    self.moved_ms = ui.now;
                }
                return;
            }
            F11 => return toggle_fullscreen(ui),
            // first an open menu, then full screen
            key::ESC => {
                if !core::mem::take(&mut self.menu) && ui.is_fullscreen() {
                    ui.set_fullscreen(false);
                }
                return;
            }
            _ => return,
        };
        self.jump(ui, jump);
    }

    fn jump(&mut self, ui: &Ui, by: i64) {
        if let Some(film) = self.film.as_mut().filter(|_| self.drag.is_none()) {
            film.player.seek(film.player.position(self.real) + by, true, self.real);
            self.moved_ms = ui.now; // show where it went
        }
    }

    /// Hand over sound, then decode while there is time and go to the picture that is due.
    fn advance(&mut self, ui: &Ui, hidden: bool) {
        // a hidden window sends no frame that could be waited for
        let waits = self.bench == Some(Pacing::Shown);
        let out = |f: u32| {
            f != ui.frames_shown()
                && !(waits && ui.frame_unconfirmed() && ui.now.wrapping_sub(self.fresh_ms) < SHOWN_LIMIT_MS)
        };
        if hidden || self.fresh.is_some_and(out) {
            self.fresh = None;
        }
        let Some(film) = &mut self.film else { return };
        let player = &mut film.player;
        let start = self.last_ms;
        let mut new = false;
        self.hungry = player.feed();
        while self.fresh.is_none() && !new && player.wants_step() {
            // not when the next picture is due before a packet can be decoded
            let due = player.wait(self.real).filter(|_| player.is_playing() && !player.is_seeking());
            let waiting = player.frame().is_some() && player.has_next();
            if waiting && due.is_some_and(|t| t < 2_000) {
                break;
            }
            player.step(self.real);
            self.hungry = player.feed();
            let now = now_ms();
            self.real += i64::from(now.wrapping_sub(self.last_ms)) * 1000;
            self.last_ms = now;
            new = player.is_seeking() && player.update(self.real);
            if now.wrapping_sub(start) >= SLICE_MS {
                break;
            }
        }
        if new || player.update(self.real) {
            self.fresh = (!hidden).then(|| ui.frames_shown());
            self.fresh_ms = ui.now;
            self.screen.stale = true;
        }
    }

    /// When to run again without input. Nothing is asked for while the film is paused and there is nothing to decode.
    fn plan(&mut self, ui: &mut Ui) {
        let Some(film) = &self.film else { return };
        if film.player.wants_step() || self.hungry {
            ui.request_frame_in(1);
        } else if self.fresh.is_some() {
            ui.request_frame_in(8); // a picture that found the back buffer still waiting is drawn again
        } else if let Some(wait) = film.player.wait(self.real) {
            ui.request_frame_in((wait / 1000) as u32);
        }
    }
}

/// The system says no where it may not be: the window then stays as it is.
fn toggle_fullscreen(ui: &mut Ui) {
    let full = ui.is_fullscreen();
    ui.set_fullscreen(!full);
}

/// The window's menus (the system adds "Close" to File). A bare key is never a shortcut: those are only shown,
/// and `keyboard` handles them.
fn menus() -> [Menu; 3] {
    [
        Menu::new("File").item("Open...", "Ctrl+O").item("Open subtitles...", ""),
        Menu::new("Playback")
            .item_hint("Play or pause", "Space")
            .sep()
            .item_hint("Back 5 seconds", "Left")
            .item_hint("Forward 5 seconds", "Right")
            .sep()
            .item("Mute or unmute", ""),
        Menu::new("View").item_hint("Full screen", "F"),
    ]
}
