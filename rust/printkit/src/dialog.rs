//! The Print dialog: a fixed window with the preview at the left and the choices at the right. It runs in the
//! program that prints, over its window, and returns when it is closed.
//!
//! ```ignore
//! printkit::dialog::print(ui, "PDF", &mut pages);   // `pages` implements printkit::Source
//! printkit::dialog::print_text(ui, "Notes", &mut lines, options);   // `lines` implements printkit::text::Lines
//! ```

use crate::compose::{self, Line, Marks, Sheet};
use crate::pdf::{Info, Writer};
use crate::setup::{self, Include, Margins, Pages, Quality, Scale, Setup, CUSTOM_PAPER, MARGIN_MM, PAPERS, PAPER_MM, PERCENT, PER_SHEET};
use crate::text::{self, Lines, Options, TextDoc};
use crate::Source;
use alloc::format;
use alloc::string::{String, ToString};
use alloc::vec::Vec;
use core::cell::RefCell;
use meokit::chooser::{self, Answer, Chooser, Filter};
use meokit::gfx::{font_height, text_width, Font, Surface};
use meokit::ui::{self, key, theme, Ui};
use meokit::win::Opts;
use meokit::{fs, random, sandbox, settings};

const WIDTH: i32 = 720;
const HEIGHT: i32 = 436;
/// The column of the preview.
const LEFT: i32 = 264;
/// The room of the sheet in it: an A4 sheet fills it.
const PREVIEW_W: i32 = 200;
const PREVIEW_H: i32 = 283;
/// The least room of the sheet number between the two arrows.
const NUMBER_W: i32 = 56;
/// Width of the wide controls, of a number field and of a range field.
const CONTROL: i32 = 296;
const NUMBER_FIELD: i32 = 56;
const RANGE_FIELD: i32 = 96;
/// Where the second column of check boxes starts, from the first.
const SECOND: i32 = 220;
/// Text pages added to the file in one frame.
const TEXT_STEP: usize = 16;
const ROW: i32 = 24;
const PAD: i32 = theme::SP4;
/// Where the choices are kept, in the home folder.
const KEPT: &str = ".printdialog";
const KEPT_TEXT: &str = ".printdialog-text";
const SECTIONS: [&str; 3] = ["Layout", "Header and footer", "PDF"];
const FILTER: Filter = Filter::Only("PDF files", "pdf");

/// What is typed into the fields.
struct Fields {
    range: String,
    paper_w: String,
    paper_h: String,
    /// Top, bottom, left, right.
    margins: [String; 4],
    percent: String,
    title: String,
    author: String,
    password: String,
}

/// A file that is being written, one sheet in each frame.
struct Saving {
    writer: Writer,
    path: String,
    selected: Vec<usize>,
    next: usize,
}

/// What is printed: pictures of pages ([`Source`]) or text ([`Lines`]). Through a trait object, so that a
/// program that prints only pictures carries no font.
trait Document {
    fn name(&self) -> &str;
    fn folder(&self) -> String;
    /// The number of pages with these choices.
    fn pages(&mut self, setup: &Setup) -> usize;
    /// The page the user is at, after `pages`.
    fn current(&self) -> usize;
    fn is_text(&self) -> bool {
        false
    }
    fn has_selection(&self) -> bool {
        false
    }
    /// Sheet `index` of the `selected` pages as pixels.
    fn preview(&mut self, setup: &Setup, selected: &[usize], index: usize, dpi100: u32, marks: &Marks) -> Option<Sheet>;
    /// Add sheet `index` of the `selected` pages to the file.
    fn write(&mut self, writer: &mut Writer, setup: &Setup, selected: &[usize], index: usize, marks: &Marks) -> Option<()>;
    /// What the file needs after the last sheet.
    fn finish(&mut self, _: &mut Writer) -> Option<()> {
        Some(())
    }
}

struct Pictures<'a>(&'a mut dyn Source);

impl Document for Pictures<'_> {
    fn name(&self) -> &str {
        self.0.name()
    }

    fn folder(&self) -> String {
        self.0.folder()
    }

    fn pages(&mut self, _: &Setup) -> usize {
        self.0.pages()
    }

    fn current(&self) -> usize {
        self.0.current()
    }

    fn preview(&mut self, setup: &Setup, selected: &[usize], index: usize, dpi100: u32, marks: &Marks) -> Option<Sheet> {
        compose::sheet(setup, self.0, selected, index, dpi100, marks)
    }

    fn write(&mut self, writer: &mut Writer, setup: &Setup, selected: &[usize], index: usize, marks: &Marks) -> Option<()> {
        let (dpi, quality) = setup.quality.values();
        let s = compose::sheet(setup, self.0, selected, index, dpi * 100, marks)?;
        let frame = c3pixel::frame::Frame::new(&s.pixels, s.width, s.height, s.width)?;
        let source = c3pixel::jpeg_enc::Source::Xrgb(frame);
        let jpeg = c3pixel::jpeg_enc::encode(&source, quality, c3pixel::jpeg_enc::Subsampling::S420).ok()?;
        writer.page(setup.sheet(), &jpeg, (s.width, s.height))
    }
}

impl Document for TextDoc<'_> {
    fn name(&self) -> &str {
        self.lines.name()
    }

    fn folder(&self) -> String {
        self.lines.folder()
    }

    fn pages(&mut self, setup: &Setup) -> usize {
        self.paginate(setup, setup.pages == Pages::Selection)
    }

    fn current(&self) -> usize {
        TextDoc::current(self)
    }

    fn is_text(&self) -> bool {
        true
    }

    fn has_selection(&self) -> bool {
        self.lines.selection().is_some()
    }

    fn preview(&mut self, setup: &Setup, selected: &[usize], index: usize, dpi100: u32, marks: &Marks) -> Option<Sheet> {
        TextDoc::preview(self, setup, *selected.get(index)?, dpi100, marks, index, selected.len())
    }

    fn write(&mut self, writer: &mut Writer, setup: &Setup, selected: &[usize], index: usize, marks: &Marks) -> Option<()> {
        let page = *selected.get(index)?;
        TextDoc::write(self, writer, setup, page, marks.title, marks.date, index, selected.len())
    }

    fn finish(&mut self, writer: &mut Writer) -> Option<()> {
        TextDoc::finish(self, writer)
    }
}

struct Dialog {
    /// The app's window, which the dialog and the file chooser stand over.
    owner: i32,
    setup: Setup,
    fields: Fields,
    open: usize,
    /// The sheet of the preview, from 0.
    at: usize,
    /// The preview and what it was made from.
    preview: Option<((Setup, Vec<usize>, usize, String), Option<Sheet>)>,
    made: u32,
    date: String,
    created: String,
    chooser: Option<Chooser>,
    saving: Option<Saving>,
    failed: &'static str,
}

fn kept_path(name: &str) -> String {
    fs::join(&sandbox::home_dir(), name)
}

/// Today as the header writes it ("18 Dec 2026") and as a PDF file does ("20261218105302"); empty without a clock.
fn today() -> (String, String) {
    let text = settings::time_text().unwrap_or_default();
    // "Fri Dec 18 10:53:02 +07 2026"
    let w: Vec<&str> = text.split_whitespace().collect();
    let [_, month, day, time, .., year] = w[..] else { return (String::new(), String::new()) };
    let number = "JanFebMarAprMayJunJulAugSepOctNovDec".find(month).map_or(1, |i| i / 3 + 1);
    let clock: String = time.chars().filter(char::is_ascii_digit).collect();
    (format!("{} {} {}", day, month, year), format!("{}{:02}{:0>2}{}", year, number, day, clock))
}

/// A line of text in the system's font, as coverage.
fn draw_line(text: &str) -> Line {
    let width = text_width(Font::Body, text).clamp(1, 2048);
    let height = font_height(Font::Body);
    let mut px = alloc::vec![0u32; (width * height) as usize];
    {
        let mut s = Surface::over(&mut px, width, height);
        s.fill(0, 0, width, height, 0xFFFF_FFFF);
        s.text(Font::Body, 0, 0, text, 0xFF00_0000);
    }
    let coverage = px.iter().map(|p| 255 - (p & 255) as u8).collect();
    Line { width: width as usize, height: height as usize, coverage }
}

/// Show the Print dialog of `app` over its window `over`, for the pages of `source`. Returns when it is closed,
/// which also happens when `over` is asked to close: the app then gets `close_requested` in its next frame.
pub fn print(over: &mut Ui, app: &str, source: &mut dyn Source) {
    let setup = Setup::load(&fs::read_to_string(&kept_path(KEPT)).unwrap_or_default());
    run(over, app, &mut Pictures(source), setup);
}

/// [`print`] for plain text.
pub fn print_text(over: &mut Ui, app: &str, lines: &mut dyn Lines, options: Options) {
    let kept = fs::read_to_string(&kept_path(KEPT_TEXT)).unwrap_or_default();
    let mut setup = Setup::text().with(&kept);
    setup.line_numbers = options.line_numbers;
    // a page of text stands on a sheet of its own, at its own size
    (setup.per_sheet, setup.scale) = (1, Scale::Fit);
    run(over, app, &mut TextDoc::new(lines, options), setup);
}

fn run(over: &mut Ui, app: &str, doc: &mut dyn Document, setup: Setup) {
    let (date, created) = today();
    let fields = Fields {
        range: String::new(),
        paper_w: setup.custom_mm.0.to_string(),
        paper_h: setup.custom_mm.1.to_string(),
        margins: setup.margin_mm.map(|m| m.to_string()),
        percent: setup.percent.to_string(),
        title: String::from(doc.name()),
        author: String::new(),
        password: String::new(),
    };
    let mut d = Dialog { owner: over.window_id(), setup, fields, open: 0, at: 0, preview: None, made: 0, date, created, chooser: None, saving: None, failed: "" };
    let opts = Opts { title: "Print", pos: None, size: (WIDTH, HEIGHT), flags: 0 };
    over.run_over_yielding(&opts, |ui| d.frame(ui, app, doc));
    meokit::editor::wipe_password(&mut d.fields.password);
}

/// A number typed into a field, within `limits`.
fn number(text: &str, limits: (u32, u32)) -> Option<u32> {
    text.trim().parse().ok().filter(|n| (limits.0..=limits.1).contains(n))
}

/// A row: the label at the left, the control, `width` wide, ending 8 pixels from the right edge.
fn row(ui: &mut Ui, label: &str, width: i32, control: impl FnOnce(&mut Ui)) {
    ui.row_h(ROW, |ui| {
        ui.spacer(PAD);
        ui.label(label);
        ui.push_right(width + PAD);
        control(ui);
    });
}

fn index_of<T: PartialEq + Copy>(all: &[T], value: T) -> usize {
    all.iter().position(|&v| v == value).unwrap_or(0)
}

/// A segmented control over the values of `all`.
fn choice<T: PartialEq + Copy>(ui: &mut Ui, names: &[&str], all: &[T], value: &mut T) {
    let mut at = index_of(all, *value);
    ui.segmented(names, &mut at);
    *value = all[at.min(all.len() - 1)];
}

/// A row that is a label and a segmented control.
fn choice_row<T: PartialEq + Copy>(ui: &mut Ui, label: &str, names: &[&str], all: &[T], value: &mut T) {
    row(ui, label, ui::segmented_width(names), |ui| choice(ui, names, all, value));
}

/// Two number fields side by side, with `sign` dim between them if there is one.
fn pair(ui: &mut Ui, label: &str, first: &mut String, sign: Option<&str>, second: &mut String) {
    let between = sign.map_or(0, |s| text_width(Font::Small, s) + theme::ROW_GAP);
    row(ui, label, 2 * NUMBER_FIELD + theme::ROW_GAP + between, |ui| {
        ui.text_input_w(first, NUMBER_FIELD);
        if let Some(sign) = sign {
            ui.muted(sign);
        }
        ui.text_input_w(second, NUMBER_FIELD);
    });
}

/// A row of one or two check boxes, in two columns.
fn checks(ui: &mut Ui, first: (&str, &mut bool), second: Option<(&str, &mut bool)>) {
    ui.row_h(ROW, |ui| {
        ui.spacer(PAD);
        let from = ui.width_available();
        ui.checkbox(first.0, first.1);
        if let Some((label, value)) = second {
            ui.spacer((SECOND - (from - ui.width_available()) - theme::ROW_GAP).max(0));
            ui.checkbox(label, value);
        }
    });
}

impl Dialog {
    /// Take the typed numbers into the setup. Returns what is wrong with them, if anything.
    fn read_fields(&mut self) -> &'static str {
        let f = &self.fields;
        let s = &mut self.setup;
        let mut wrong = "";
        if s.paper == CUSTOM_PAPER {
            match (number(&f.paper_w, PAPER_MM), number(&f.paper_h, PAPER_MM)) {
                (Some(w), Some(h)) => s.custom_mm = (w, h),
                _ => wrong = "Paper sides are 50 to 600 mm",
            }
        }
        if s.margins == Margins::Custom {
            for (to, typed) in s.margin_mm.iter_mut().zip(&f.margins) {
                match number(typed, (0, MARGIN_MM)) {
                    Some(v) => *to = v,
                    None => wrong = "Margins are 0 to 100 mm",
                }
            }
        }
        if s.scale == Scale::Percent && s.per_sheet == 1 {
            match number(&f.percent, PERCENT) {
                Some(p) => s.percent = p,
                None => wrong = "The scale is 10 to 400",
            }
        }
        wrong
    }

    fn frame(&mut self, ui: &mut Ui, app: &str, doc: &mut dyn Document) {
        ui.menubar(app, &[]);
        ui.edge_to_edge();
        ui.row_gap(0);
        self.write_next(ui, doc);
        let mut wrong = self.read_fields();
        let pages = doc.pages(&self.setup);
        // a choice the document has no control for is not left behind from before
        if pages <= 1 && !doc.has_selection() {
            (self.setup.pages, self.setup.include) = (Pages::All, Include::All);
        }
        let selected = setup::selection(&self.setup, &self.fields.range, pages, doc.current());
        match &selected {
            None => wrong = "Not a range of pages",
            Some(s) if s.is_empty() => wrong = "No pages to print",
            Some(s) if doc.is_text() && s.len() > text::MAX_PAGES => wrong = "Over 4096 pages: choose a range",
            Some(_) => {}
        }
        let selected = selected.unwrap_or_default();
        let count = compose::sheets(&self.setup, selected.len());
        self.at = self.at.min(count.saturating_sub(1));

        let before = (self.setup.clone(), self.fields.range.clone(), self.fields.title.clone());
        // the two columns are drawn one after the other; the cell lets both closures hold the same state
        let both = RefCell::new((&mut *self, &mut *doc));
        ui.columns(
            LEFT,
            |ui| {
                let (d, doc) = &mut *both.borrow_mut();
                d.left(ui, &mut **doc, &selected, count);
            },
            |ui| {
                let (d, doc) = &mut *both.borrow_mut();
                d.right(ui, &mut **doc, pages, wrong);
            },
        );
        // the preview and the buttons were made from what has just been changed
        if before != (self.setup.clone(), self.fields.range.clone(), self.fields.title.clone()) {
            ui.request_frame();
        }
        self.choose(ui, doc, selected);
        let escape = matches!(ui.key_pressed(), Some(k) if k.plain() && k.code == key::ESC);
        if escape && !ui.modal_open() && self.chooser.is_none() {
            ui.close();
        }
    }

    fn left(&mut self, ui: &mut Ui, doc: &mut dyn Document, selected: &[usize], count: usize) {
        ui.canvas().fill(0, 0, LEFT, HEIGHT, theme::desktop());
        ui.spacer(((HEIGHT - PREVIEW_H - theme::SP4 - theme::CTRL_H) / 2).max(0));
        let area = ui.place(ui.width_available(), PREVIEW_H);
        let wanted = (self.setup.clone(), selected.to_vec(), self.at, self.fields.title.clone());
        if self.preview.as_ref().is_none_or(|p| p.0 != wanted) {
            let (sw, sh) = self.setup.sheet();
            // the most pixels per inch at which the sheet is no larger than its room
            let most = |room: i32, side: i64| (i64::from(room + 1) * 720_000 - 1) / side;
            let dpi100 = most(PREVIEW_W, sw).min(most(PREVIEW_H, sh)) as u32;
            let marks = Marks { title: &self.fields.title, date: &self.date, text: &draw_line };
            let sheet = if selected.is_empty() { None } else { doc.preview(&self.setup, selected, self.at, dpi100, &marks) };
            self.preview = Some((wanted, sheet));
            self.made = self.made.wrapping_add(1);
        }
        if let Some((_, Some(sheet))) = &self.preview {
            let (w, h) = (sheet.width as i32, sheet.height as i32);
            let (x, y) = (area.x + (LEFT - w) / 2, area.y + (area.h - h) / 2);
            ui.canvas().blit(x, y, w, h, &sheet.pixels, self.made);
        }
        let label = match count {
            0 => String::from("No pages"),
            _ if self.setup.per_sheet > 1 => format!("Sheet {} of {}", self.at + 1, count),
            _ => format!("{} of {}", self.at + 1, count),
        };
        let at = self.at;
        let mut to = at;
        ui.spacer(theme::SP4);
        ui.row(|ui| {
            let room = text_width(Font::Small, &label).max(NUMBER_W);
            ui.spacer(((LEFT - 2 * theme::ICON_BTN_W - room) / 2 - 2 * theme::ROW_GAP).max(0));
            if ui.glyph_button("back", at > 0, false) {
                to = at - 1;
            }
            let text = ui.place(room, theme::CTRL_H);
            let x = text.x + (text.w - text_width(Font::Small, &label)) / 2;
            ui.canvas().text(Font::Small, x, text.y + (text.h - font_height(Font::Small)) / 2, &label, theme::text2());
            if ui.glyph_button("fwd", at + 1 < count, false) {
                to = at + 1;
            }
        });
        if to != at {
            self.at = to;
            ui.request_frame();
        }
    }

    fn right(&mut self, ui: &mut Ui, doc: &mut dyn Document, pages: usize, wrong: &'static str) {
        ui.spacer(theme::SP2);
        const PRINTER: &str = "Save as PDF";
        let width = text_width(Font::Body, PRINTER);
        row(ui, "Printer", width, |ui| {
            let r = ui.place(width, theme::CTRL_H);
            ui.canvas().text(Font::Body, r.x, r.y + (r.h - font_height(Font::Body)) / 2, PRINTER, theme::text2());
        });
        let selection = doc.has_selection();
        if pages > 1 || selection {
            let mut names = alloc::vec!["All", "Current", "Range"];
            let mut all = alloc::vec![Pages::All, Pages::Current, Pages::Range];
            if selection {
                names.push("Selection");
                all.push(Pages::Selection);
            }
            let range = if self.setup.pages == Pages::Range { RANGE_FIELD + theme::ROW_GAP } else { 0 };
            row(ui, "Pages", ui::segmented_width(&names) + range, |ui| {
                choice(ui, &names, &all, &mut self.setup.pages);
                if self.setup.pages == Pages::Range {
                    ui.text_input_w(&mut self.fields.range, RANGE_FIELD);
                }
            });
        }
        if pages > 1 {
            let all = [Include::All, Include::Odd, Include::Even];
            choice_row(ui, "Include", &["All", "Odd", "Even"], &all, &mut self.setup.include);
        }
        let mut papers: Vec<&str> = PAPERS.iter().map(|p| p.0).collect();
        papers.push("Custom");
        row(ui, "Paper", CONTROL, |ui| {
            ui.dropdown_w(&papers, &mut self.setup.paper, CONTROL);
        });
        if self.setup.paper == CUSTOM_PAPER {
            pair(ui, "Size (mm)", &mut self.fields.paper_w, Some("x"), &mut self.fields.paper_h);
        }
        choice_row(ui, "Orientation", &["Portrait", "Landscape"], &[false, true], &mut self.setup.landscape);
        choice_row(ui, "Colour", &["Colour", "Black and white"], &[false, true], &mut self.setup.gray);
        for (i, name) in SECTIONS.iter().enumerate() {
            let open = self.open == i;
            if ui.section_row(name, open) && !open {
                self.open = i;
                ui.request_frame();
            }
            if open {
                match i {
                    0 => self.layout(ui, doc.is_text()),
                    1 => self.marks(ui, doc.is_text()),
                    _ => self.file(ui, doc.is_text()),
                }
            }
        }

        let status = match &self.saving {
            Some(s) => format!("Saving page {} of {}...", s.next + 1, compose::sheets(&self.setup, s.selected.len())),
            None if !wrong.is_empty() => String::from(wrong),
            None => String::from(self.failed),
        };
        let ready = wrong.is_empty() && self.saving.is_none() && self.chooser.is_none();
        ui.spacer((ui.height_available() - theme::CTRL_H - theme::SP4).max(0));
        let (mut cancel, mut save) = (false, false);
        ui.row(|ui| {
            ui.spacer(PAD);
            let width = ui::text_button_width("Cancel") + ui::text_button_width("Save...") + theme::ROW_GAP;
            let room = ui.width_available() - width - PAD - theme::ROW_GAP;
            let text = ui.place(room.max(0), theme::CTRL_H);
            let shown = ui::fit_text(Font::Small, &status, text.w);
            let y = text.y + (text.h - font_height(Font::Small)) / 2;
            let color = if self.saving.is_some() { theme::text2() } else { theme::text_red() };
            ui.canvas().text(Font::Small, text.x, y, &shown, color);
            cancel = ui.button("Cancel");
            save = ui.primary_button_enabled("Save...", ready);
        });
        if cancel {
            ui.close();
        } else if save {
            self.ask(ui, doc);
        }
    }

    fn layout(&mut self, ui: &mut Ui, text: bool) {
        let all = [Margins::None, Margins::Narrow, Margins::Normal, Margins::Custom];
        choice_row(ui, "Margins", &["None", "Narrow", "Normal", "Custom"], &all, &mut self.setup.margins);
        if self.setup.margins == Margins::Custom {
            let [top, bottom, left, right] = &mut self.fields.margins;
            pair(ui, "Top, bottom (mm)", top, None, bottom);
            pair(ui, "Left, right (mm)", left, None, right);
        }
        if text {
            choice_row(ui, "Font size", &["8", "9", "10", "11", "12"], &[8, 9, 10, 11, 12], &mut self.setup.font);
            return;
        }
        // several pages on a sheet are always fitted
        if self.setup.per_sheet == 1 {
            let names = ["Fit", "Actual", "Percent"];
            let field = if self.setup.scale == Scale::Percent { NUMBER_FIELD + theme::ROW_GAP } else { 0 };
            row(ui, "Scale", ui::segmented_width(&names) + field, |ui| {
                choice(ui, &names, &[Scale::Fit, Scale::Actual, Scale::Percent], &mut self.setup.scale);
                if self.setup.scale == Scale::Percent {
                    ui.text_input_w(&mut self.fields.percent, NUMBER_FIELD);
                }
            });
        }
        choice_row(ui, "Pages per sheet", &["1", "2", "4", "6", "9"], &PER_SHEET, &mut self.setup.per_sheet);
    }

    fn marks(&mut self, ui: &mut Ui, text: bool) {
        let s = &mut self.setup;
        checks(ui, ("Title", &mut s.title), Some(("Date", &mut s.date)));
        checks(ui, ("Page number", &mut s.number), text.then_some(("Line numbers", &mut s.line_numbers)));
    }

    fn file(&mut self, ui: &mut Ui, text: bool) {
        row(ui, "Title", CONTROL, |ui| {
            ui.text_input_w(&mut self.fields.title, CONTROL);
        });
        row(ui, "Author", CONTROL, |ui| {
            ui.text_input_w(&mut self.fields.author, CONTROL);
        });
        if !text {
            let all = [Quality::Low, Quality::Medium, Quality::High];
            choice_row(ui, "Image quality", &["Low", "Medium", "High"], &all, &mut self.setup.quality);
        }
        ui.row_h(ROW, |ui| {
            ui.spacer(PAD);
            ui.label("Password");
            ui.push_right(CONTROL + PAD);
            // where the field starts: an empty one says so
            let at = ui.place(0, theme::CTRL_H);
            ui.spacer(-theme::ROW_GAP);
            ui.password_input(&mut self.fields.password);
            if self.fields.password.is_empty() {
                let y = at.y + (at.h - font_height(Font::Small)) / 2;
                ui.canvas().text(Font::Small, at.x + theme::SP4, y, "None", theme::text2());
            }
            ui.spacer(PAD);
        });
    }

    /// Ask where the file goes.
    fn ask(&mut self, ui: &mut Ui, doc: &mut dyn Document) {
        let name = doc.name();
        let stem = name.rsplit_once('.').map_or(name, |p| p.0);
        // never the name of the document itself: a copy of pictures would replace a document of text
        let suffix = if name.to_ascii_lowercase().ends_with(".pdf") { " (print)" } else { "" };
        match chooser::choose_save_over(ui, self.owner, FILTER, &format!("{}{}.pdf", stem, suffix), &doc.folder()) {
            Ok(c) => {
                self.chooser = Some(c);
                self.failed = "";
            }
            Err(_) => self.failed = "No file chooser",
        }
        ui.request_frame();
    }

    fn choose(&mut self, ui: &mut Ui, doc: &mut dyn Document, selected: Vec<usize>) {
        let Some(answer) = self.chooser.as_mut().and_then(|c| c.poll(ui)) else { return };
        self.chooser = None;
        ui.request_frame();
        let Answer::Chosen(choice) = answer else { return };
        let title = if self.fields.title.trim().is_empty() { doc.name() } else { self.fields.title.trim() };
        let info = Info { title, author: self.fields.author.trim(), created: &self.created };
        match Writer::new(&info, &self.fields.password, random::fill) {
            Some(writer) => self.saving = Some(Saving { writer, path: String::from(choice.path()), selected, next: 0 }),
            None => self.failed = "Can't protect the file now",
        }
    }

    /// Add the next sheets; after the last one, write the file and close.
    fn write_next(&mut self, ui: &mut Ui, doc: &mut dyn Document) {
        let Some(saving) = self.saving.as_mut() else { return };
        // the frame that says "Saving page" is shown first
        if ui.frames_shown() == 0 {
            return;
        }
        ui.request_frame();
        let count = compose::sheets(&self.setup, saving.selected.len());
        if saving.next < count {
            let marks = Marks { title: &self.fields.title, date: &self.date, text: &draw_line };
            // a picture takes a frame of its own; text is quick
            let step = if doc.is_text() { TEXT_STEP.min(count - saving.next) } else { 1 };
            for _ in 0..step {
                if doc.write(&mut saving.writer, &self.setup, &saving.selected, saving.next, &marks).is_none() {
                    self.saving = None;
                    self.failed = "A page could not be drawn";
                    return;
                }
                saving.next += 1;
            }
            return;
        }
        let Some(mut saving) = self.saving.take() else { return };
        let done = doc.finish(&mut saving.writer).and_then(|()| saving.writer.finish());
        match done.map(|file| fs::save(&saving.path, &file)) {
            Some(Ok(())) => {
                let name = if doc.is_text() { KEPT_TEXT } else { KEPT };
                let _ = fs::write(&kept_path(name), self.setup.store().as_bytes());
                ui.close();
            }
            _ => self.failed = "The file could not be saved",
        }
    }
}
