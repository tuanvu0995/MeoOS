//! The "Share" dialog of Files and System Settings (docs/network/sharing.md): access and password, then the address of
//! the folder with its QR code. Design: share-flow-light.png, share-flow-dark.png.

use alloc::format;
use alloc::string::String;

use meokit::gfx::{font_height, rgb, text_width, Font};
use meokit::share::{self, View};
use meokit::ui::{theme, Rect, Ui};
use meokit::{fs, qr};

const WINDOW: &str = "Share";
const WIDTH: i32 = 416;
const FIELD_W: i32 = 168;
/// The box of the QR code and the white border in modules.
const QR_BOX: i32 = 104;
const QR_BORDER: i32 = 2;

enum Step {
    Setup { write: usize, password: String, error: &'static str },
    Shared,
}

/// One open dialog, for one folder.
pub struct Dialog {
    path: String,
    step: Step,
}

impl Dialog {
    /// For a folder: its address when it is shared already, else the question how to share it.
    pub fn new(path: &str) -> Dialog {
        let shared = share::view().is_some_and(|v| v.shares.iter().any(|s| s.path == path));
        let step = if shared { Step::Shared } else { Step::Setup { write: 0, password: String::new(), error: "" } };
        Dialog { path: String::from(path), step }
    }

    /// Draws the dialog's window; call it in every frame while it is open. False: it is closed.
    pub fn draw(&mut self, ui: &mut Ui) -> bool {
        let name = fs::file_name(&self.path);
        match &mut self.step {
            Step::Setup { write, password, error } => {
                let height = 2 * (theme::ROW_H + theme::ROW_GAP) + if error.is_empty() { 0 } else { theme::ROW_H };
                let title = format!("Share {}", name);
                let mut entered = false;
                let pressed = ui.form_window(WINDOW, &title, WIDTH, height, &["Cancel", "Share"], false, |ui| {
                    ui.segmented_row("Access", &["Read only", "Read and write"], write);
                    let at = ui.place(0, 0);
                    let width = ui.width_available();
                    let y = at.y + (theme::ROW_H - font_height(Font::Body)) / 2;
                    ui.canvas().text(Font::Body, at.x, y, "Password", theme::fg());
                    let field = FIELD_W + theme::ROW_GAP + generate_width();
                    let r = Rect { x: at.x + width - field, y: at.y, w: field, h: theme::ROW_H };
                    entered |= password_field(ui, r, password);
                    ui.spacer(theme::ROW_H);
                    if !error.is_empty() {
                        ui.error_label(error);
                    }
                });
                match pressed {
                    Some(0) => {
                        ui.password_wipe(password);
                        return false;
                    }
                    p if p == Some(1) || entered => match share::put(&self.path, *write == 1, Some(password)) {
                        Ok(()) => {
                            ui.password_wipe(password);
                            self.step = Step::Shared;
                            ui.request_frame();
                        }
                        Err(e) => {
                            *error = e.message();
                            ui.request_frame();
                        }
                    },
                    _ => {}
                }
                true
            }
            Step::Shared => {
                let view = share::view().unwrap_or_default();
                // the port is known once the server listens
                ui.request_frame_in(500);
                let title = format!("{} is shared", name);
                let url = url_of(&view, &self.path);
                let pressed = ui.form_window(WINDOW, &title, WIDTH, QR_BOX, &["Stop sharing", "Done"], false, |ui| {
                    let at = ui.place(0, 0);
                    let width = ui.width_available();
                    if let Some(code) = url.as_deref().and_then(|u| qr::encode(u.as_bytes())) {
                        draw_qr(ui, at.x, at.y, &code);
                    }
                    let x = at.x + QR_BOX + theme::SP6;
                    let r = Rect { x, y: at.y, w: width - QR_BOX - theme::SP6, h: QR_BOX };
                    ui.region(r, |ui| {
                        ui.label(url.as_deref().unwrap_or("No network"));
                        ui.value_row("User name", &view.user);
                        if ui.button_enabled("Copy address", url.is_some()) {
                            if let Some(u) = &url {
                                meokit::sys::clipboard_set(u);
                            }
                        }
                    });
                });
                match pressed {
                    Some(0) => {
                        let _ = share::remove(&self.path);
                        ui.request_frame();
                        false
                    }
                    Some(1) => false,
                    _ => true,
                }
            }
        }
    }
}

fn generate_width() -> i32 {
    text_width(Font::Small, "Generate") + 2 * (theme::BTN_PAD + theme::BORDER)
}

/// A masked field with "Generate" at its right, filling `r`. True: Enter was pressed in the field.
pub fn password_field(ui: &mut Ui, r: Rect, password: &mut String) -> bool {
    let button = generate_width();
    let y = r.y + (r.h - theme::CTRL_H) / 2;
    let mut entered = false;
    ui.region(Rect { x: r.x, y, w: r.w - button - theme::ROW_GAP, h: theme::CTRL_H }, |ui| {
        entered = ui.password_input(password).1;
    });
    if ui.button_at(r.x + r.w - button, y, "Generate") {
        if let Some(p) = share::generate_password() {
            ui.password_wipe(password);
            password.push_str(&p);
        }
    }
    entered
}

fn url_of(view: &View, path: &str) -> Option<String> {
    let s = view.shares.iter().find(|s| s.path == path)?;
    share::url(view.port, &s.name)
}

/// Black on white in both themes, so that every camera reads it.
fn draw_qr(ui: &mut Ui, x: i32, y: i32, code: &qr::Code) {
    let modules = code.size as i32 + 2 * QR_BORDER;
    let unit = (QR_BOX / modules).max(1);
    let start = (QR_BOX - modules * unit) / 2 + QR_BORDER * unit;
    let s = ui.canvas();
    s.fill(x, y, QR_BOX, QR_BOX, rgb(255, 255, 255));
    for row in 0..code.size {
        for col in 0..code.size {
            if code.get(col, row) {
                s.fill(x + start + col as i32 * unit, y + start + row as i32 * unit, unit, unit, rgb(0, 0, 0));
            }
        }
    }
}
