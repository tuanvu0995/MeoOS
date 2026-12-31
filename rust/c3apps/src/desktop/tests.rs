//! Host tests (tools/test-desktop.sh).

use super::grid::{Cell, Dir, Grid, IconSize, Rect};
use super::grid::Insets;
use super::positions::{Positions, ENTRIES_MAX};
use super::shortcut::{self, Target};
use super::wallpaper::{place, Position};
use alloc::string::String;
use alloc::vec::Vec;

fn cell(col: i32, row: i32) -> Cell {
    Cell { col, row }
}

// ---- shortcuts ----

#[test]
fn a_covered_strip_moves_and_narrows_the_grid() {
    let m = IconSize::Small.metrics();
    let free = Grid::new(1280, 776, &m);
    let g = Grid::within(1280, 776, &m, Insets { left: 41, right: 0, bottom: 0 });
    assert_eq!(g.rect(cell(0, 0)).x, free.rect(cell(0, 0)).x + 41);
    assert_eq!(g.at(g.rect(cell(1, 1)).x, g.rect(cell(1, 1)).y), cell(1, 1));
    assert!(Grid::within(1280, 776, &m, Insets { left: 0, right: 0, bottom: 120 }).rows < free.rows);
}

#[test]
fn shortcut_round_trip() {
    let path = |p: &str| Target::Path(p.into());
    for t in [Target::App("terminal".into()), path("/home/meo/a b=c; rm.txt"), path("/")] {
        assert_eq!(shortcut::parse(shortcut::write(&t).unwrap().as_bytes()), Some(t));
    }
}

#[test]
fn shortcut_to_textedit_opens_the_editor() {
    assert_eq!(shortcut::parse(b"shortcut 1\napp=textedit\n"), Some(Target::App("editor".into())));
    assert_eq!(shortcut::parse(b"shortcut 1\npath=/textedit\n"), Some(Target::Path("/textedit".into())));
}

#[test]
fn shortcut_longest_path_fits_the_file_limit() {
    let t = Target::Path(alloc::format!("/{}", "a".repeat(shortcut::PATH_MAX - 1)));
    let text = shortcut::write(&t).unwrap();
    assert!(text.len() <= shortcut::FILE_MAX);
    assert_eq!(shortcut::parse(text.as_bytes()), Some(t));
    assert_eq!(shortcut::write(&Target::Path("/".to_owned() + &"a".repeat(shortcut::PATH_MAX))), None);
}

#[test]
fn shortcut_refuses_bad_targets() {
    for bad in ["", "Terminal", "a b", "../x", "x;reboot", "abcdefghijklmnopqrstuvwxyz0123456"] {
        assert_eq!(shortcut::write(&Target::App(bad.into())), None, "{bad}");
    }
    for bad in ["", "notes.md", "/a/../b", "/a/./b", "/a\nb", "/a\tb", "/a\0b"] {
        assert_eq!(shortcut::write(&Target::Path(bad.into())), None, "{bad:?}");
    }
}

#[test]
fn shortcut_refuses_bad_files() {
    let bad: [&[u8]; 8] = [
        b"", b"shortcut 1\n", b"shortcut 2\napp=files\n", b"app=files\n", b"shortcut 1\napp=files\npath=/x\n",
        b"shortcut 1\napp=\n", b"shortcut 1\ncommand=reboot\n", b"shortcut 1\napp=\xff\n",
    ];
    for b in bad {
        assert_eq!(shortcut::parse(b), None, "{:?}", String::from_utf8_lossy(b));
    }
    let mut long = b"shortcut 1\napp=files\n".to_vec();
    long.resize(shortcut::FILE_MAX + 1, b'\n');
    assert_eq!(shortcut::parse(&long), None);
    // a later version may add lines
    assert_eq!(shortcut::parse(b"shortcut 1\nicon=x\napp=files\n"), Some(Target::App("files".into())));
}

#[test]
fn shortcut_names() {
    assert_eq!(shortcut::display_name("Terminal.shortcut"), "Terminal");
    assert_eq!(shortcut::display_name("notes.md"), "notes.md");
    assert_eq!(shortcut::display_name(".shortcut"), ".shortcut");
    assert!(!shortcut::is_shortcut(".shortcut"));
}

// ---- grid ----

fn grid() -> Grid {
    Grid::new(1280, 776, &IconSize::Small.metrics())
}

#[test]
fn grid_size_and_points() {
    let g = grid();
    assert_eq!((g.cols, g.rows), (15, 9));
    assert_eq!(g.rect(cell(1, 2)), Rect { x: 84, y: 164, w: 80, h: 80 });
    assert_eq!(g.at(84, 164), cell(1, 2));
    assert_eq!(g.at(83, 163), cell(0, 1));
    assert_eq!(g.at(-50, 5000), cell(0, 8));
    let tiny = Grid::new(10, 10, &IconSize::Large.metrics());
    assert_eq!((tiny.cols, tiny.rows), (1, 1));
    assert_eq!(IconSize::from_setting(99), IconSize::Small);
}

#[test]
fn every_cell_is_inside_the_area() {
    for size in [IconSize::Small, IconSize::Normal, IconSize::Large] {
        for (w, h) in [(800, 576), (1280, 776), (1920, 1056)] {
            let g = Grid::new(w, h, &size.metrics());
            for c in g.cells() {
                let r = g.rect(c);
                assert!(r.x >= 0 && r.y >= 0 && r.x + r.w <= w && r.y + r.h <= h);
            }
        }
    }
}

#[test]
fn selection_rectangle() {
    let g = grid();
    let items = [Some(cell(0, 0)), Some(cell(1, 0)), None, Some(cell(1, 1))];
    assert_eq!(g.touched(&items, &Rect::between(100, 60, 20, 10)), [0, 1]);
    assert_eq!(g.touched(&items, &Rect::between(0, 0, 2, 2)), []);
}

#[test]
fn arrow_keys() {
    let g = grid();
    let items = [Some(cell(0, 0)), Some(cell(0, 1)), Some(cell(1, 0)), Some(cell(3, 5)), None];
    assert_eq!(g.next(&items, cell(0, 0), Dir::Down), Some(1));
    assert_eq!(g.next(&items, cell(0, 0), Dir::Right), Some(2));
    assert_eq!(g.next(&items, cell(1, 0), Dir::Right), Some(3));
    assert_eq!(g.next(&items, cell(3, 5), Dir::Left), Some(1));
    assert_eq!(g.next(&items, cell(0, 0), Dir::Up), None);
}

// ---- positions ----

#[test]
fn new_items_fill_free_cells() {
    let mut p = Positions::default();
    p.set("b", cell(0, 0));
    p.set("same", cell(0, 0));
    assert_eq!(p.place(&["a", "b", "same", "c"], &grid()), [
        Some(cell(0, 1)), Some(cell(0, 0)), Some(cell(0, 2)), Some(cell(0, 3))
    ]);
}

#[test]
fn a_position_survives_a_smaller_screen() {
    let mut p = Positions::default();
    p.set("a", cell(14, 8));
    let small = Grid::new(400, 300, &IconSize::Small.metrics());
    assert_eq!(p.place(&["a"], &small), [Some(cell(0, 0))]);
    assert_eq!(p.place(&["a"], &grid()), [Some(cell(14, 8))]);
}

#[test]
fn a_full_desktop() {
    let g = Grid::new(170, 170, &IconSize::Small.metrics());
    assert_eq!((g.cols, g.rows), (2, 2));
    let placed = Positions::default().place(&["a", "b", "c", "d", "e"], &g);
    assert_eq!(placed.iter().flatten().count(), 4);
    assert_eq!(placed[4], None);
}

#[test]
fn positions_file() {
    let mut p = Positions::default();
    p.set("my file.txt", cell(3, 4));
    p.set(" x", cell(0, 1));
    p.set("two\nlines", cell(1, 1));
    assert_eq!(p.to_text(), "positions 1\n0 1  x\n3 4 my file.txt\n");
    assert_eq!(Positions::parse(&p.to_text()), p);
    let damaged = Positions::parse("positions 1\nx y z\n1\n-1 2 a\n5000 1 b\n1 2\n1 2 \n1 2 ok\n");
    assert_eq!(damaged.to_text(), "positions 1\n1 2 ok\n");
    assert_eq!(Positions::parse("positions 9\n1 2 a\n"), Positions::default());
}

#[test]
fn positions_are_limited() {
    let mut p = Positions::default();
    for i in 0..ENTRIES_MAX + 5 {
        p.set(&alloc::format!("f{i}"), cell(0, 0));
    }
    assert_eq!(p.to_text().lines().count(), ENTRIES_MAX + 1);
    p.set("f0", cell(7, 7));
    assert_eq!(p.get("f0"), Some(cell(7, 7)));
}

#[test]
fn rename_and_forget() {
    let mut p = Positions::default();
    p.set("a", cell(2, 2));
    p.set("b", cell(3, 3));
    p.rename("a", "c");
    p.keep_only(&["c"]);
    assert_eq!((p.get("a"), p.get("b"), p.get("c")), (None, None, Some(cell(2, 2))));
}

#[test]
fn dropping_items() {
    let (g, names) = (grid(), ["a", "b", "c", "d"]);
    let mut p = Positions::default();
    let placed = p.place(&names, &g);
    // a and b move one row down: b goes to c's cell, which is taken, so to the nearest free one
    p.drop_items(&names, &placed, &[0, 1], (0, 1), &g);
    let after = p.place(&names, &g);
    assert_eq!(after[2..], placed[2..]);
    assert_eq!(after[0], Some(cell(0, 1)));
    assert_eq!(after[1], Some(cell(1, 2)));
    // far outside: the corner
    p.drop_items(&names, &after, &[3], (100, 100), &g);
    assert_eq!(p.get("d"), Some(cell(14, 8)));
}

#[test]
fn dropping_never_stacks_items() {
    let g = Grid::new(330, 250, &IconSize::Small.metrics());
    let names: Vec<String> = (0..g.cols * g.rows - 1).map(|i| alloc::format!("f{i}")).collect();
    let names: Vec<&str> = names.iter().map(String::as_str).collect();
    let mut p = Positions::default();
    for step in 0..60 {
        let placed = p.place(&names, &g);
        let mut seen: Vec<Cell> = placed.iter().flatten().copied().collect();
        seen.sort();
        seen.dedup();
        assert_eq!(seen.len(), names.len());
        p.drop_items(&names, &placed, &[step % names.len(), (step * 3 + 1) % names.len()], (1, -1), &g);
    }
}

// ---- wallpaper ----

#[test]
fn dropped_files_take_the_free_cells_at_the_drop() {
    let g = grid();
    let mut p = Positions::default();
    p.set("there", cell(2, 2));
    p.set("moved", cell(0, 0));
    p.land(&["a", "b", "moved"], cell(2, 2), &g);
    assert_eq!(p.get("there"), Some(cell(2, 2)));
    // the drop cell is taken: the nearest free ones, one each
    assert_eq!(p.get("a"), Some(cell(1, 2)));
    assert_eq!(p.get("b"), Some(cell(2, 1)));
    assert_eq!(p.get("moved"), Some(cell(2, 3)));
}

#[test]
fn a_picture_is_placed_by_its_position() {
    let at = |picture, position| place(picture, (1280, 800), position).unwrap();
    let fill = at((1000, 1000), Position::Fill);
    assert_eq!((fill.scaled, fill.from, fill.at, fill.size), ((1280, 1280), (0, 240), (0, 0), (1280, 800)));
    let fit = at((1000, 1000), Position::Fit);
    assert_eq!((fit.scaled, fit.from, fit.at, fit.size), ((800, 800), (0, 0), (240, 0), (800, 800)));
    let small = at((100, 50), Position::Centre);
    assert_eq!((small.scaled, small.from, small.at, small.size), ((100, 50), (0, 0), (590, 375), (100, 50)));
    let large = at((2000, 900), Position::Centre);
    assert_eq!((large.from, large.at, large.size), ((360, 50), (0, 0), (1280, 800)));
}

#[test]
fn an_empty_picture_or_screen_has_no_place() {
    assert_eq!(place((0, 5), (10, 10), Position::Fill), None);
    assert_eq!(place((5, 5), (10, 0), Position::Fit), None);
}

mod pictures {
    use super::super::pictures::{Painter, PICTURES};
    use super::super::wallpaper::Position;

    const BACK: u32 = 0x010203;

    fn render(p: &Painter, w: usize, h: i32) -> Vec<Vec<u32>> {
        (0..h)
            .map(|y| {
                let mut row = vec![0; w];
                p.row(y, 0, &mut row);
                row
            })
            .collect()
    }

    #[test]
    fn fill_covers_every_pixel_at_any_screen_shape() {
        for picture in &PICTURES {
            for size in [(800, 600), (1280, 800), (1920, 1080), (600, 900), (32, 20)] {
                let painter = Painter::new(picture, false, Position::Fill, size, BACK);
                assert!(render(&painter, size.0 as usize, size.1).iter().flatten().all(|&px| px != BACK), "{}", picture.name);
            }
        }
    }

    #[test]
    fn fit_and_centre_leave_the_background_around() {
        let fit = render(&Painter::new(&PICTURES[0], false, Position::Fit, (800, 800), BACK), 800, 800);
        assert_eq!(fit[149][400], BACK); // 800 x 500 in the middle
        assert_ne!(fit[150][400], BACK);
        assert_eq!(fit[650][400], BACK);
        let centre = render(&Painter::new(&PICTURES[0], false, Position::Centre, (1400, 900), BACK), 1400, 900);
        assert_eq!(centre[450][59], BACK);
        assert_ne!(centre[450][60], BACK);
        assert_eq!(centre[49][700], BACK);
    }

    #[test]
    fn a_part_of_a_row_is_the_same_as_the_whole_row() {
        for picture in &PICTURES {
            let painter = Painter::new(picture, true, Position::Fill, (640, 400), BACK);
            for (y, whole) in render(&painter, 640, 400).iter().enumerate() {
                let mut part = vec![0; 100];
                painter.row(y as i32, 437, &mut part);
                assert_eq!(part, whole[437..537], "{} row {}", picture.name, y);
            }
        }
    }

    #[test]
    fn the_hills_have_their_sky_sun_and_land() {
        let light = render(&Painter::new(&PICTURES[0], false, Position::Fill, (1280, 800), BACK), 1280, 800);
        assert_eq!(light[100][100], 0xE9D9C0);
        assert_eq!(light[400][960], 0xF7F0DF);
        assert_eq!(light[520][980], 0x5F7F80); // the cat
        assert_eq!(light[799][640], 0x5F7F80);
        let dark = render(&Painter::new(&PICTURES[0], true, Position::Fill, (1280, 800), BACK), 1280, 800);
        assert_eq!(dark[100][100], 0x3B4252);
    }

    #[test]
    fn the_sun_and_the_cat_have_smooth_edges() {
        for size in [(1280, 800), (1920, 1080)] {
            let light = render(&Painter::new(&PICTURES[0], false, Position::Fill, size, BACK), size.0 as usize, size.1);
            let flat = [0xE9D9C0, 0xF7F0DF, 0x5F7F80];
            let mixed = |x: usize, y: usize, w: usize, h: usize| {
                light[y..y + h].iter().flat_map(|row| &row[x..x + w]).filter(|&px| !flat.contains(px)).count()
            };
            // both sizes are as wide as or wider than the design: scaled by the width, cut at top and bottom
            let at = |v: usize| v * size.0 as usize / 1280;
            let down = |v: usize| at(v) - (at(800) - size.1 as usize) / 2;
            // the top of the sun, where it is nearly level, and the cat
            assert!(mixed(at(920), down(362), at(80), at(8)) > 8, "{size:?}");
            assert!(mixed(at(890), down(430), at(160), at(140)) > 200, "{size:?}");
        }
    }
}
