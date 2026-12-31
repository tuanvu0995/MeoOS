//! The preview window of Files (Space, or Preview in the menu): a picture or a frame of a video in a window
//! sized to its ratio, a song with its cover and tags, or the tile and name of anything else. It follows the
//! selection; the arrows go to the next or previous item, Space and Escape close it. Nothing is decoded here
//! (crate::previews).
//!
//! `update` runs with the main window and keeps what is to be shown; `draw` only shows it.

use crate::fileinfo;
use crate::files_rules as rules;
use crate::folder::Folder;
use crate::previews::{self, Previews};
use alloc::format;
use alloc::string::String;
use alloc::vec::Vec;
use meokit::fs;
use meokit::gfx::{Color, Font};
use meokit::size;
use meokit::ui::{self, key, theme, Icon, Rect, Ui};
use thumbs::State;

/// Longest side of a picture in the window: the width inside a window 360 px wide. A tall one is this high.
const PICTURE_SIDE: i32 = 358;
/// Narrowest content: that of the window of a song.
const MIN_W: i32 = 294;
/// The content of the windows of a song and of anything else, above the status bar.
const SONG_H: i32 = 120;
const PLAIN_H: i32 = 88;
const PAD: i32 = 12;
const COVER: i32 = 96;
const TILE: i32 = 64;
const GLYPH: i32 = 36;
const LINE: i32 = 20;
const PLAY: i32 = 44;
/// The triangle on it (tools/design/genicons.py, MARKS).
const PLAY_MARK: i32 = 28;

/// A picture as it is blitted.
struct Image {
    w: i32,
    h: i32,
    px: Vec<u32>,
    version: u32,
}

enum Content {
    Picture { image: Image, video: bool },
    Song { title: String, artist: String, album: String, cover: Option<Image> },
    Plain { icon: Icon, name: String, detail: String },
}

struct Shown {
    /// What it was made of: the folder, how often it was read, the name and size.
    of: (String, u32, String, u64),
    title: String,
    left: String,
    right: String,
    content: Content,
}

impl Shown {
    /// The window's size with the frame's side lines, without the title bar.
    fn window(&self) -> (i32, i32) {
        let (w, h) = match &self.content {
            Content::Picture { image, .. } => (image.w.max(MIN_W), image.h.max(PLAIN_H)),
            Content::Song { .. } => (MIN_W, SONG_H),
            Content::Plain { .. } => (MIN_W, PLAIN_H),
        };
        (w + 2 * theme::BORDER, h + theme::STATUS_BAR_H + theme::BORDER)
    }
}

/// What a key or click in the window asks of Files.
pub enum Action {
    None,
    Close,
    /// To the item so many places further.
    Step(isize),
    /// Open the video that is shown.
    Play,
}

#[derive(Default)]
pub struct Preview {
    open: bool,
    /// Opened, closed or showing something else since the program last looked at the second window (`seen`).
    changed: bool,
    shown: Option<Shown>,
    /// The size the window was opened with, and the one asked for last.
    opened: Option<(i32, i32)>,
    asked: (i32, i32),
}

/// "0:48", "3:52", "1:02:03"
fn length(micros: u64) -> String {
    let s = micros / 1_000_000;
    if s >= 3600 {
        format!("{}:{:02}:{:02}", s / 3600, s / 60 % 60, s % 60)
    } else {
        format!("{}:{:02}", s / 60, s % 60)
    }
}

fn image(picture: &thumbs::Picture, under: Color, stamp: u32) -> Image {
    let (w, h) = (picture.image.width() as i32, picture.image.height() as i32);
    Image { w, h, px: previews::flatten(picture, under), version: stamp ^ under ^ (w as u32) << 16 ^ h as u32 }
}

impl Preview {
    pub fn is_open(&self) -> bool {
        self.open
    }

    pub fn open(&mut self) {
        self.open = true;
        self.changed = true;
    }

    pub fn close(&mut self) {
        let was = self.open;
        *self = Preview::default();
        self.changed = was;
    }

    /// Is the second window behind? Then the main window asks for another frame, in every run of its closure:
    /// one run may be a dry one whose requests are dropped.
    pub fn changed(&self) -> bool {
        self.changed
    }

    /// The program is about to bring the second window up to date.
    pub fn seen(&mut self) {
        self.changed = false;
    }

    /// Follow the selection of `folder`, and ask for what is not there yet. Call it in every frame of the main
    /// window, after the items were drawn and before `Previews::work`.
    pub fn update(&mut self, previews: &mut Previews, folder: &Folder) {
        if !self.open {
            return;
        }
        let at = folder.sel.cursor.filter(|&i| folder.sel.is_selected(i));
        let Some((at, e)) = at.and_then(|i| folder.entries.get(i).map(|e| (i, e))) else {
            self.close();
            return;
        };
        let size = u64::from(e.size);
        let of = (folder.dir.clone(), folder.read, e.name.clone(), size);
        if self.shown.as_ref().is_some_and(|s| s.of == of) {
            return;
        }
        // a search result's name is its path from the folder
        let name = fs::file_name(&e.name);
        let video = !e.is_dir && previews::is_video(name);
        let song = !e.is_dir && !video && rules::kind(name) == rules::Kind::Music;
        let max_side = if song { COVER } else { PICTURE_SIDE } as u16;
        let look = if e.is_dir { None } else { previews.look(&e.name, size, max_side) };
        if look.as_ref().is_some_and(|l| l.state == State::Waiting) {
            return; // what was shown stays until the next one is there
        }
        let bytes = size::short(size);
        let mut right = bytes.clone();
        // stands for the pixels in the frame's hash: another for another file or another reading of it
        let stamp = e.name.bytes().fold(folder.read ^ size as u32, |h, b| h.wrapping_mul(31).wrapping_add(u32::from(b)));
        let media = look.as_ref().and_then(|l| l.media);
        let duration = media.and_then(|m| m.duration).map(length);
        let content = match look.as_ref().map(|l| &l.state) {
            _ if song => {
                right = duration.map_or(bytes.clone(), |d| format!("{}, {}", d, bytes));
                let text = |t: Option<&String>| t.map_or(String::new(), |t| rules::drawn(t));
                let title = text(media.map(|m| &m.title));
                let cover = match look.as_ref().map(|l| &l.state) {
                    Some(State::Ready { picture, .. }) => {
                        let mut cover = image(picture, theme::bg(), stamp);
                        previews::round_corners(&mut cover.px, cover.w, cover.h, theme::bg());
                        Some(cover)
                    }
                    _ => None,
                };
                Content::Song {
                    title: if title.is_empty() { rules::drawn(name) } else { title },
                    artist: text(media.map(|m| &m.artist)),
                    album: text(media.map(|m| &m.album)),
                    cover,
                }
            }
            Some(State::Ready { picture, .. }) => {
                if let Some((w, h)) = look.as_ref().and_then(|l| l.original) {
                    right = match &duration {
                        Some(d) => format!("{} x {}, {}, {}", w, h, d, bytes),
                        None => format!("{} x {}, {}", w, h, bytes),
                    };
                }
                Content::Picture { image: image(picture, theme::desktop(), stamp), video }
            }
            _ => {
                // a folder behind a link is not walked
                let detail = if e.is_dir && !e.is_link {
                    let n = fs::read_dir(&fs::join(&folder.dir, &e.name)).map(|l| l.len());
                    right = String::new(); // the size of what is in it is not known without reading it all
                    n.map_or(String::new(), |n| format!("{} item{}", n, if n == 1 { "" } else { "s" }))
                } else {
                    if e.is_dir {
                        right = String::new();
                    }
                    fileinfo::kind_name(name, e.is_dir, false)
                };
                Content::Plain { icon: folder.icon_of(at), name: rules::drawn(name), detail }
            }
        };
        self.changed = true;
        self.shown = Some(Shown {
            of,
            title: rules::drawn(name),
            left: format!("{} of {}", at + 1, folder.entries.len()),
            right,
            content,
        });
    }

    /// The second window, once there is something to show in it. Its size is set once; `draw` resizes it.
    pub fn window(&mut self) -> Option<(&'static str, i32, i32)> {
        if !self.open {
            return None;
        }
        let shown = self.shown.as_ref()?;
        let (w, h) = *self.opened.get_or_insert_with(|| shown.window());
        if self.asked == (0, 0) {
            self.asked = (w, h);
        }
        Some(("Preview", w, h))
    }

    pub fn draw(&mut self, ui: &mut Ui) -> Action {
        let Some(shown) = &self.shown else { return Action::None };
        let want = shown.window();
        if want != self.asked {
            self.asked = want;
            ui.resize_window(want.0, want.1);
        }
        ui.set_title(&shown.title);
        // left to itself the close button would end the window only, and it would open again
        ui.intercept_close(true);
        ui.edge_to_edge();
        let mut action = match ui.key_pressed().map(|k| k.code) {
            _ if ui.close_requested() => Action::Close,
            Some(key::ESC) => Action::Close,
            Some(key::LEFT | key::UP) => Action::Step(-1),
            Some(key::RIGHT | key::DOWN) => Action::Step(1),
            _ if ui.char_typed() == Some(' ') => Action::Close,
            _ => Action::None,
        };
        let top = ui.place(0, 0).y;
        let w = ui.width_available();
        let h = want.1 - theme::STATUS_BAR_H - theme::BORDER;
        match &shown.content {
            Content::Picture { image, video } => {
                ui.canvas().fill(0, top, w, h, theme::desktop());
                ui.canvas().blit((w - image.w) / 2, top + (h - image.h) / 2, image.w, image.h, &image.px, image.version);
                if *video {
                    let r = Rect { x: (w - PLAY) / 2, y: top + (h - PLAY) / 2, w: PLAY, h: PLAY };
                    ui.canvas().rrect(r.x, r.y, r.w, r.h, theme::RADIUS, theme::icon_dark());
                    let inset = (PLAY - PLAY_MARK) / 2;
                    ui.canvas().icon(PLAY_MARK, "playmark", r.x + inset, r.y + inset, theme::icon_light());
                    if ui.area(r).clicked {
                        action = Action::Play;
                    }
                }
            }
            Content::Song { title, artist, album, cover } => {
                ui.canvas().fill(0, top, w, h, theme::bg());
                match cover {
                    Some(c) => ui.canvas().blit(PAD + (COVER - c.w) / 2, top + PAD + (COVER - c.h) / 2, c.w, c.h, &c.px, c.version),
                    None => ui::draw_large_icon(ui.canvas(), Icon::Music, PAD, top + PAD, COVER, GLYPH),
                }
                let x = PAD + COVER + PAD;
                let lines = [(Font::Bold, title, theme::fg()), (Font::Body, artist, theme::text2()), (Font::Body, album, theme::text2())];
                for (i, (font, text, color)) in lines.into_iter().enumerate() {
                    let text = ui::fit_text(font, text, w - x - PAD);
                    ui.canvas().text(font, x, top + PAD + i as i32 * LINE, &text, color);
                }
            }
            Content::Plain { icon, name, detail } => {
                ui.canvas().fill(0, top, w, h, theme::bg());
                ui::draw_large_icon(ui.canvas(), *icon, PAD, top + PAD, TILE, GLYPH);
                let x = PAD + TILE + PAD;
                for (i, (font, text, color)) in [(Font::Bold, name, theme::fg()), (Font::Body, detail, theme::text2())].into_iter().enumerate() {
                    let text = ui::fit_text(font, text, w - x - PAD);
                    ui.canvas().text(font, x, top + PAD + i as i32 * LINE, &text, color);
                }
            }
        }
        ui.status_bar_parts(&shown.left, &shown.right, false);
        action
    }
}
