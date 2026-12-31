//! The Usage view: what uses the system volume, by folder of the user's home. The tree is walked a few folders
//! per frame, so that the window stays live. Only what the user may read is counted; links are not followed.

use alloc::format;
use alloc::string::String;
use alloc::vec::Vec;
use meokit::fs;
use meokit::gfx::{font_height, text_width, Color, Font};
use meokit::ui::{self, theme, Icon, Rect, Ui};

use crate::volumes::{heading, table_head, BLOCK_GAP, SIDE};
use crate::words;

const FOLDERS_PER_STEP: usize = 8;
const NAME_W: i32 = 120;
const SIZE_W: i32 = 72;
const BAR_H: i32 = 8;
const PATH_H: i32 = 20;

pub struct Item {
    pub name: String,
    pub bytes: u64,
}

#[derive(Default)]
pub struct Usage {
    /// The folder whose folders are counted.
    pub home: String,
    /// Its folders; they grow while the walk runs.
    pub items: Vec<Item>,
    /// Folders still to read, each with the index of its top-level item.
    pending: Vec<(String, usize)>,
}

impl Usage {
    pub fn start() -> Usage {
        let mut usage = Usage { home: meokit::sandbox::home_dir(), ..Usage::default() };
        for entry in fs::read_dir(&usage.home).unwrap_or_default() {
            if entry.is_dir && !entry.is_link {
                usage.pending.push((fs::join(&usage.home, &entry.name), usage.items.len()));
                usage.items.push(Item { name: entry.name, bytes: 0 });
            }
        }
        usage
    }

    pub fn running(&self) -> bool {
        !self.pending.is_empty()
    }

    pub fn step(&mut self) {
        for _ in 0..FOLDERS_PER_STEP {
            let Some((path, top)) = self.pending.pop() else { return };
            // a folder that cannot be read stays in the "not counted" figure
            for entry in fs::read_dir(&path).unwrap_or_default() {
                if entry.is_link {
                    continue;
                }
                if entry.is_dir {
                    self.pending.push((format!("{}/{}", path, entry.name), top));
                } else {
                    self.items[top].bytes = self.items[top].bytes.saturating_add(entry.size);
                }
            }
        }
    }

    /// The folders, the largest first.
    fn sorted(&self) -> Vec<&Item> {
        let mut items: Vec<&Item> = self.items.iter().collect();
        items.sort_by(|a, b| b.bytes.cmp(&a.bytes).then_with(|| a.name.cmp(&b.name)));
        items
    }

    /// The folder of a row of the page, else the home folder: what "Show in Files" opens.
    pub fn folder(&self, row: Option<usize>) -> String {
        let items = self.sorted();
        row.and_then(|i| items.get(i)).map_or_else(|| self.home.clone(), |i| fs::join(&self.home, &i.name))
    }
}

/// The name a folder is listed under, with its tile; `None` is the box of the NVMe disk tile.
fn looks(name: &str) -> (&str, Option<Icon>, Color) {
    match name {
        ".trash" => ("Trash", Some(Icon::Bin), theme::blue()),
        ".appdata" => ("App data", None, theme::green()),
        "Apps" => (name, None, theme::green()),
        _ => (name, Some(Icon::Folder), theme::yellow()),
    }
}

/// The page: the system volume's totals, and a row with a bar for every folder of the home folder.
pub fn page(ui: &mut Ui, usage: &Usage, volume: Option<(u64, u64)>, selected: &mut Option<usize>) {
    let (total, used) = volume.unwrap_or((0, 0));
    let figure = format!("{} used, {} free", words::size(used), words::size(total.saturating_sub(used)));
    ui.spacer(BLOCK_GAP);
    heading(ui, "MeoOS", &figure);
    ui.spacer(BLOCK_GAP);
    let w = ui.width_available();
    let path = ui.place(w, PATH_H);
    ui.canvas().text(Font::Body, path.x + SIDE, path.y + (path.h - font_height(Font::Body)) / 2, &usage.home, theme::text2());
    ui.spacer(BLOCK_GAP);
    table_head(ui, |s, r| {
        let y = r.y + (r.h - font_height(Font::Body)) / 2;
        s.text(Font::Body, r.x + SIDE, y, "Folder", theme::text2());
        s.text(Font::Body, r.x + r.w - SIDE - text_width(Font::Body, "Size"), y, "Size", theme::text2());
    });
    let items = usage.sorted();
    ui.spaced_rows(items.len(), selected, SIDE, |s, i, r, accent| {
        let (name, icon, color) = looks(&items[i].name);
        let ink = if accent { theme::on_accent() } else { theme::fg() };
        let y = r.y + (r.h - font_height(Font::Body)) / 2;
        let tile_y = r.y + (r.h - theme::ICON_TILE) / 2;
        match icon {
            Some(icon) => ui::draw_tile(s, icon, r.x + SIDE, tile_y, theme::ICON_TILE, color),
            None => {
                let inset = (theme::ICON_TILE - theme::ICON_GLYPH) / 2;
                s.fill(r.x + SIDE, tile_y, theme::ICON_TILE, theme::ICON_TILE, color);
                s.icon10("box", r.x + SIDE + inset, tile_y + inset, theme::on_accent());
            }
        }
        let name_x = r.x + SIDE + theme::ICON_TILE + SIDE;
        s.text(Font::Body, name_x, y, &ui::fit_text(Font::Body, name, NAME_W - theme::ICON_TILE - SIDE), ink);
        let bar_x = r.x + SIDE + NAME_W + SIDE;
        let bar = Rect { x: bar_x, y: r.y + (r.h - BAR_H) / 2, w: r.x + r.w - SIDE - SIZE_W - SIDE - bar_x, h: BAR_H };
        let share = (items[i].bytes.min(used) as u128 * bar.w as u128 / u128::from(used.max(1))) as i32;
        s.fill(bar.x, bar.y, bar.w, bar.h, theme::bar_bg());
        // the light design marks the largest folder in the accent
        let fill = if i == 0 && !theme::is_dark() { theme::pink() } else { theme::teal() };
        s.fill(bar.x, bar.y, share, bar.h, fill);
        let size = words::size(items[i].bytes);
        s.text(Font::Body, r.x + r.w - SIDE - text_width(Font::Body, &size), y, &size, ink);
    });
}
