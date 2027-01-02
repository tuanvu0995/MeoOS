//! The desktop's icon grid: cell sizes, which cells exist, and finding items by point, rectangle or arrow key.
//! Cells are counted from the top left corner and filled column by column.

use alloc::vec::Vec;

/// The setting "Icon size".
#[derive(Clone, Copy, Debug, PartialEq)]
pub enum IconSize {
    Small,
    Normal,
    Large,
}

/// Measures of one icon size, in pixels unless said otherwise (docs/ui/desktop.md, "Icon sizes").
#[derive(Clone, Copy, Debug, PartialEq)]
pub struct Metrics {
    /// Side of the coloured tile.
    pub tile: i32,
    /// Side of the drawing on the tile.
    pub glyph: i32,
    pub cell_w: i32,
    pub cell_h: i32,
    /// Characters in one of the two lines of a name.
    pub chars: usize,
}

impl IconSize {
    /// From the stored setting; anything unknown is the default.
    pub fn from_setting(v: i32) -> Self {
        match v {
            1 => IconSize::Normal,
            2 => IconSize::Large,
            _ => IconSize::Small,
        }
    }

    pub fn metrics(self) -> Metrics {
        match self {
            IconSize::Small => Metrics { tile: 32, glyph: 20, cell_w: 80, cell_h: 80, chars: 10 },
            IconSize::Normal => Metrics { tile: 48, glyph: 28, cell_w: 96, cell_h: 96, chars: 13 },
            IconSize::Large => Metrics { tile: 64, glyph: 36, cell_w: 112, cell_h: 112, chars: 15 },
        }
    }
}

/// A cell: column from the left, row from the top.
#[derive(Clone, Copy, Debug, PartialEq, Eq, PartialOrd, Ord)]
pub struct Cell {
    pub col: i32,
    pub row: i32,
}

#[derive(Clone, Copy, Debug, PartialEq)]
pub struct Rect {
    pub x: i32,
    pub y: i32,
    pub w: i32,
    pub h: i32,
}

impl Rect {
    /// The rectangle between two corners given in any order (a selection drawn with the pointer).
    pub fn between(ax: i32, ay: i32, bx: i32, by: i32) -> Self {
        Rect { x: ax.min(bx), y: ay.min(by), w: (ax - bx).abs(), h: (ay - by).abs() }
    }

    pub fn intersects(&self, o: &Rect) -> bool {
        self.x < o.x + o.w && o.x < self.x + self.w && self.y < o.y + o.h && o.y < self.y + self.h
    }
}

#[derive(Clone, Copy, Debug, PartialEq)]
pub enum Dir {
    Left,
    Right,
    Up,
    Down,
}

/// Free space around the grid, in pixels.
pub const MARGIN: i32 = 4;

/// The cells that fit on an area of the given size. There is always at least one.
#[derive(Clone, Copy, Debug, PartialEq)]
pub struct Grid {
    pub cols: i32,
    pub rows: i32,
    cell_w: i32,
    cell_h: i32,
    /// Where the first column starts: what lies left of it is not the desktop's (a dock on that edge).
    left: i32,
}

/// Strips of the desktop's window that something else covers.
#[derive(Clone, Copy, Debug, Default, PartialEq)]
pub struct Insets {
    pub left: i32,
    pub right: i32,
    pub bottom: i32,
}

impl Grid {
    pub fn new(width: i32, height: i32, m: &Metrics) -> Self {
        Grid {
            cols: ((width - 2 * MARGIN) / m.cell_w).max(1),
            rows: ((height - 2 * MARGIN) / m.cell_h).max(1),
            cell_w: m.cell_w,
            cell_h: m.cell_h,
            left: 0,
        }
    }

    /// The grid of an area of which the strips `i` are covered.
    pub fn within(width: i32, height: i32, m: &Metrics, i: Insets) -> Self {
        Grid { left: i.left, ..Grid::new(width - i.left - i.right, height - i.bottom, m) }
    }

    pub fn contains(&self, c: Cell) -> bool {
        (0..self.cols).contains(&c.col) && (0..self.rows).contains(&c.row)
    }

    /// Every cell in the order in which new items fill the desktop.
    pub fn cells(&self) -> impl Iterator<Item = Cell> {
        let rows = self.rows;
        (0..self.cols).flat_map(move |col| (0..rows).map(move |row| Cell { col, row }))
    }

    pub fn rect(&self, c: Cell) -> Rect {
        Rect { x: MARGIN + self.left + c.col * self.cell_w, y: MARGIN + c.row * self.cell_h, w: self.cell_w, h: self.cell_h }
    }

    /// The cell at a point; a point outside the grid gives the nearest cell.
    pub fn at(&self, x: i32, y: i32) -> Cell {
        Cell {
            col: (x - MARGIN - self.left).div_euclid(self.cell_w).clamp(0, self.cols - 1),
            row: (y - MARGIN).div_euclid(self.cell_h).clamp(0, self.rows - 1),
        }
    }

    /// Indexes of the items whose cell a rectangle touches.
    pub fn touched(&self, items: &[Option<Cell>], r: &Rect) -> Vec<usize> {
        let hit = |c: &Option<Cell>| c.is_some_and(|c| self.rect(c).intersects(r));
        items.iter().enumerate().filter(|(_, c)| hit(c)).map(|(i, _)| i).collect()
    }

    /// The item an arrow key goes to from cell `from`: the nearest one in that direction, where a step
    /// sideways counts double so that the focus stays in its row or column when it can.
    pub fn next(&self, items: &[Option<Cell>], from: Cell, dir: Dir) -> Option<usize> {
        let cost = |c: Cell| {
            let (dc, dr) = (c.col - from.col, c.row - from.row);
            let (ahead, side) = match dir {
                Dir::Left => (-dc, dr),
                Dir::Right => (dc, dr),
                Dir::Up => (-dr, dc),
                Dir::Down => (dr, dc),
            };
            (ahead > 0).then_some(ahead + 2 * side.abs())
        };
        let costs = items.iter().enumerate().filter_map(|(i, c)| Some((cost((*c)?)?, i)));
        costs.min().map(|(_, i)| i)
    }
}
