//! What the user chose, and what follows from it: which pages are printed and where each stands on a sheet.
//! All lengths are in hundredths of a point.

use alloc::format;
use alloc::string::String;
use alloc::vec::Vec;

/// Paper names and sizes in millimetres, portrait. The entry after the last one is "Custom".
pub const PAPERS: [(&str, u32, u32); 5] =
    [("A4", 210, 297), ("A5", 148, 210), ("A3", 297, 420), ("Letter", 216, 279), ("Legal", 216, 356)];
pub const CUSTOM_PAPER: usize = PAPERS.len();
/// The pages that fit on one sheet.
pub const PER_SHEET: [usize; 5] = [1, 2, 4, 6, 9];
/// Limits of a custom paper side and of a custom margin, in millimetres.
pub const PAPER_MM: (u32, u32) = (50, 600);
pub const MARGIN_MM: u32 = 100;
/// Limits of the scale in percent.
pub const PERCENT: (u32, u32) = (10, 400);
/// Limits of the size of printed text in points.
pub const FONT: (u32, u32) = (8, 12);

const NARROW_MM: u32 = 6;
const NORMAL_MM: u32 = 15;
/// The band a line of header or footer takes.
pub const BAND: i64 = 1800;
/// Space between the pages of one sheet.
const BETWEEN: i64 = 1134;

#[derive(Clone, Copy, PartialEq, Eq, Debug)]
pub enum Pages {
    All,
    Current,
    Range,
    /// The lines selected in a text; only text offers it.
    Selection,
}

#[derive(Clone, Copy, PartialEq, Eq, Debug)]
pub enum Include {
    All,
    Odd,
    Even,
}

#[derive(Clone, Copy, PartialEq, Eq, Debug)]
pub enum Margins {
    None,
    Narrow,
    Normal,
    Custom,
}

#[derive(Clone, Copy, PartialEq, Eq, Debug)]
pub enum Scale {
    Fit,
    Actual,
    Percent,
}

#[derive(Clone, Copy, PartialEq, Eq, Debug)]
pub enum Quality {
    Low,
    Medium,
    High,
}

impl Quality {
    /// Pixels per inch of the pictures, and the JPEG quality.
    pub fn values(self) -> (u32, u8) {
        match self {
            Quality::Low => (96, 60),
            Quality::Medium => (150, 80),
            Quality::High => (200, 90),
        }
    }
}

/// The choices of the dialog that are remembered for the next time. The password is not one of them.
#[derive(Clone, PartialEq, Eq, Debug)]
pub struct Setup {
    pub pages: Pages,
    pub include: Include,
    /// An index into `PAPERS`, or `CUSTOM_PAPER`.
    pub paper: usize,
    pub custom_mm: (u32, u32),
    pub landscape: bool,
    pub gray: bool,
    pub margins: Margins,
    /// The custom margins: top, bottom, left, right.
    pub margin_mm: [u32; 4],
    pub scale: Scale,
    pub percent: u32,
    pub per_sheet: usize,
    pub title: bool,
    pub date: bool,
    pub number: bool,
    pub quality: Quality,
    /// The size of printed text in points; of no use for pictures.
    pub font: u32,
    /// Printed text has line numbers. The app says what it starts as; it is not kept.
    pub line_numbers: bool,
}

impl Default for Setup {
    fn default() -> Setup {
        Setup {
            pages: Pages::All,
            include: Include::All,
            paper: 0,
            custom_mm: (210, 297),
            landscape: false,
            gray: false,
            margins: Margins::None,
            margin_mm: [15; 4],
            scale: Scale::Fit,
            percent: 100,
            per_sheet: 1,
            title: false,
            date: false,
            number: false,
            quality: Quality::Medium,
            font: 10,
            line_numbers: false,
        }
    }
}

impl Setup {
    /// What printing text starts with: margins, and a header with the name and the page number.
    pub fn text() -> Setup {
        Setup { margins: Margins::Normal, title: true, number: true, ..Setup::default() }
    }

    /// The text that is kept between uses: `key value` lines. `Pages` is not kept: it belongs to a document.
    pub fn store(&self) -> String {
        format!(
            "include {}\npaper {}\ncustom {} {}\nlandscape {}\ngray {}\nmargins {}\nmargin {} {} {} {}\nscale {}\n\
             percent {}\npersheet {}\ntitle {}\ndate {}\nnumber {}\nquality {}\nfont {}\n",
            self.include as u8,
            self.paper,
            self.custom_mm.0,
            self.custom_mm.1,
            self.landscape as u8,
            self.gray as u8,
            self.margins as u8,
            self.margin_mm[0],
            self.margin_mm[1],
            self.margin_mm[2],
            self.margin_mm[3],
            self.scale as u8,
            self.percent,
            self.per_sheet,
            self.title as u8,
            self.date as u8,
            self.number as u8,
            self.quality as u8,
            self.font,
        )
    }

    /// Read `store`'s text. Lines that are unknown or out of range are passed over.
    pub fn load(text: &str) -> Setup {
        Setup::default().with(text)
    }

    /// These choices with the lines of `text` over them.
    pub fn with(self, text: &str) -> Setup {
        let mut s = self;
        for line in text.lines() {
            let mut words = line.split_whitespace();
            let key = words.next().unwrap_or("");
            let mut numbers = words.map_while(|w| w.parse::<u32>().ok());
            let (Some(a), b) = (numbers.next(), numbers.next()) else { continue };
            let rest = (numbers.next(), numbers.next());
            let paper_ok = |v: u32| (PAPER_MM.0..=PAPER_MM.1).contains(&v);
            match (key, a, b) {
                ("include", 0..=2, _) => s.include = [Include::All, Include::Odd, Include::Even][a as usize],
                ("paper", _, _) if a as usize <= CUSTOM_PAPER => s.paper = a as usize,
                ("custom", _, Some(b)) if paper_ok(a) && paper_ok(b) => s.custom_mm = (a, b),
                ("landscape", _, _) => s.landscape = a == 1,
                ("gray", _, _) => s.gray = a == 1,
                ("margins", 0..=3, _) => {
                    s.margins = [Margins::None, Margins::Narrow, Margins::Normal, Margins::Custom][a as usize]
                }
                ("margin", _, Some(b)) => {
                    if let (Some(c), Some(d)) = rest {
                        if [a, b, c, d].iter().all(|&v| v <= MARGIN_MM) {
                            s.margin_mm = [a, b, c, d];
                        }
                    }
                }
                ("scale", 0..=2, _) => s.scale = [Scale::Fit, Scale::Actual, Scale::Percent][a as usize],
                ("percent", _, _) if (PERCENT.0..=PERCENT.1).contains(&a) => s.percent = a,
                ("persheet", _, _) if PER_SHEET.contains(&(a as usize)) => s.per_sheet = a as usize,
                ("title", _, _) => s.title = a == 1,
                ("date", _, _) => s.date = a == 1,
                ("number", _, _) => s.number = a == 1,
                ("quality", 0..=2, _) => s.quality = [Quality::Low, Quality::Medium, Quality::High][a as usize],
                ("font", _, _) if (FONT.0..=FONT.1).contains(&a) => s.font = a,
                _ => {}
            }
        }
        s
    }

    /// The sheet of paper, turned as chosen.
    pub fn sheet(&self) -> (i64, i64) {
        let (w, h) = PAPERS.get(self.paper).map_or(self.custom_mm, |p| (p.1, p.2));
        // A4 is given exactly, so that an A4 page on it is not scaled
        let (w, h) = match self.paper {
            0 => (59528, 84189),
            1 => (41953, 59528),
            2 => (84189, 119055),
            3 => (61200, 79200),
            4 => (61200, 100800),
            _ => (cpt(w), cpt(h)),
        };
        if self.landscape {
            (w.max(h), w.min(h))
        } else {
            (w.min(h), w.max(h))
        }
    }

    /// Margins: top, bottom, left, right.
    pub fn margin(&self) -> [i64; 4] {
        match self.margins {
            Margins::None => [0; 4],
            Margins::Narrow => [cpt(NARROW_MM); 4],
            Margins::Normal => [cpt(NORMAL_MM); 4],
            Margins::Custom => self.margin_mm.map(cpt),
        }
    }
}

/// Millimetres in hundredths of a point.
pub fn cpt(mm: u32) -> i64 {
    (i64::from(mm) * 72_000 + 127) / 254
}

/// The pages a range such as "1-3, 5" names, from 0, in the order given and each once. `None`: not a range of a
/// document of `count` pages.
pub fn parse_range(text: &str, count: usize) -> Option<Vec<usize>> {
    let mut out = Vec::new();
    let mut taken = alloc::vec![false; count];
    for part in text.split(',') {
        let number = |s: &str| s.trim().parse::<usize>().ok().filter(|&n| (1..=count).contains(&n));
        let (from, to) = match part.split_once('-') {
            Some((a, b)) => (number(a)?, number(b)?),
            None => {
                let n = number(part)?;
                (n, n)
            }
        };
        if from > to {
            return None;
        }
        for page in from - 1..to {
            if !core::mem::replace(&mut taken[page], true) {
                out.push(page);
            }
        }
    }
    Some(out)
}

/// The pages to print, from 0. `None`: the range is not valid.
pub fn selection(setup: &Setup, range: &str, count: usize, current: usize) -> Option<Vec<usize>> {
    let mut pages = match setup.pages {
        // a selection is laid out as a document of its own
        Pages::All | Pages::Selection => (0..count).collect(),
        Pages::Current => alloc::vec![current.min(count.saturating_sub(1))],
        Pages::Range => parse_range(range, count)?,
    };
    match setup.include {
        Include::All => {}
        Include::Odd => pages.retain(|p| p % 2 == 0),
        Include::Even => pages.retain(|p| p % 2 == 1),
    }
    Some(pages)
}

#[derive(Clone, Copy, PartialEq, Eq, Debug)]
pub struct Area {
    pub x: i64,
    pub y: i64,
    pub w: i64,
    pub h: i64,
}

/// The part of a sheet that holds pages: inside the margins, less the bands of header and footer.
pub fn content(setup: &Setup) -> Area {
    let (sw, sh) = setup.sheet();
    let [mt, mb, ml, mr] = setup.margin();
    let top = if setup.title || setup.date { BAND } else { 0 };
    let bottom = if setup.number { BAND } else { 0 };
    let w = (sw - ml - mr).max(BAND);
    let h = (sh - mt - mb - top - bottom).max(BAND);
    // margins that leave no room are given up evenly
    let x = if sw - ml - mr < BAND { (sw - w) / 2 } else { ml };
    Area { x, y: mt.min(sh - h) + top, w, h }
}

/// The cells of a sheet, in reading order.
pub fn cells(setup: &Setup) -> Vec<Area> {
    let (long, short) = match setup.per_sheet {
        2 => (2, 1),
        4 => (2, 2),
        6 => (3, 2),
        9 => (3, 3),
        _ => (1, 1),
    };
    let (columns, rows) = if setup.landscape { (long, short) } else { (short, long) };
    let area = content(setup);
    let w = (area.w - BETWEEN * (columns - 1)) / columns;
    let h = (area.h - BETWEEN * (rows - 1)) / rows;
    (0..rows * columns)
        .map(|i| Area { x: area.x + (i % columns) * (w + BETWEEN), y: area.y + (i / columns) * (h + BETWEEN), w, h })
        .collect()
}

/// Where a page of `size` stands for a cell: centred, at the chosen scale. It may be larger than the cell, which
/// then cuts it. Several pages on a sheet are always fitted.
pub fn place(setup: &Setup, cell: Area, size: (u32, u32)) -> Area {
    let (pw, ph) = (i64::from(size.0.max(1)), i64::from(size.1.max(1)));
    let scale = if setup.per_sheet > 1 { Scale::Fit } else { setup.scale };
    let (w, h) = match scale {
        Scale::Fit if cell.w * ph <= cell.h * pw => (cell.w, ph * cell.w / pw),
        Scale::Fit => (pw * cell.h / ph, cell.h),
        Scale::Actual => (pw, ph),
        Scale::Percent => (pw * i64::from(setup.percent) / 100, ph * i64::from(setup.percent) / 100),
    };
    Area { x: cell.x + (cell.w - w) / 2, y: cell.y + (cell.h - h) / 2, w, h }
}

#[cfg(test)]
mod tests {
    use super::*;

    #[test]
    fn ranges() {
        assert_eq!(parse_range("1-3, 5", 5), Some(alloc::vec![0, 1, 2, 4]));
        assert_eq!(parse_range("2,1,2", 3), Some(alloc::vec![1, 0]));
        for bad in ["", "0", "6", "3-1", "1-", "a", "1,,2"] {
            assert_eq!(parse_range(bad, 5), None, "{}", bad);
        }
    }

    #[test]
    fn odd_and_even_go_by_the_page_number() {
        let mut s = Setup { include: Include::Even, ..Setup::default() };
        assert_eq!(selection(&s, "", 5, 0), Some(alloc::vec![1, 3]));
        s.include = Include::Odd;
        s.pages = Pages::Current;
        assert_eq!(selection(&s, "", 5, 1), Some(alloc::vec![]));
    }

    #[test]
    fn an_a4_page_fills_an_a4_sheet() {
        let s = Setup::default();
        let cell = cells(&s)[0];
        assert_eq!(place(&s, cell, (59528, 84189)), Area { x: 0, y: 0, w: 59528, h: 84189 });
    }

    #[test]
    fn pages_per_sheet_stay_inside_the_sheet() {
        for per_sheet in PER_SHEET {
            for landscape in [false, true] {
                let s = Setup { per_sheet, landscape, margins: Margins::Normal, number: true, ..Setup::default() };
                let (sw, sh) = s.sheet();
                let all = cells(&s);
                assert_eq!(all.len(), per_sheet);
                for c in all {
                    assert!(c.x >= 0 && c.y >= 0 && c.w > 0 && c.h > 0 && c.x + c.w <= sw && c.y + c.h <= sh);
                }
            }
        }
    }

    #[test]
    fn choices_are_kept() {
        let s = Setup { paper: CUSTOM_PAPER, custom_mm: (100, 150), gray: true, per_sheet: 6, ..Setup::default() };
        assert_eq!(Setup::load(&s.store()), s);
        assert_eq!(Setup::load("paper 99\npercent 0\nnonsense"), Setup::default());
    }
}
