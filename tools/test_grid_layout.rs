// Host test wrapper for the icon grid's layout (run by tools/test-input.sh).
extern crate alloc;
#[path = "../sdk/rust/meokit/src/grid_layout.rs"]
mod grid;
use grid::{label_lines, Area, GridSize, Layout};

fn lines(name: &str, m: usize) -> (String, Option<String>) {
    label_lines(name, m)
}
fn two(a: &str, b: &str) -> (String, Option<String>) {
    (a.into(), Some(b.into()))
}

#[test]
fn names() {
    assert_eq!(lines("Documents", 10), ("Documents".into(), None));
    assert_eq!(lines("backup.c3pkg", 10), two("backup.", "c3pkg"));
    assert_eq!(lines("meeting-minutes.md", 10), two("meeting-", "minutes.md"));
    assert_eq!(lines("quarterly-report-final.md", 10), two("quarterly-", "...inal.md"));
    assert_eq!(lines("Pictures-2025", 10), two("Pictures-", "2025"));
    assert_eq!(lines("abcdefghijkl", 10), two("abcdefghij", "kl"));
    assert_eq!(lines("a-very-long-file-name-that-goes-on.txt", 15), two("a-very-long-", "file-...-on.txt"));
    // characters, not bytes
    assert_eq!(lines("ghi chú cuộc họp.txt", 10), two("ghi chú ", "...họp.txt"));
}

#[test]
fn flow_and_heights() {
    let s = GridSize::Small;
    assert_eq!((s.cell_h(1), s.cell_h(2)), (62, 80));
    // 493 px hold 6 columns; a row is as high as its highest cell
    let l = Layout::flow(s, 493, &[62, 62, 80, 62, 62, 62, 62, 62]);
    assert_eq!(l.cells[0], Area { x: 4, y: 4, w: 80, h: 62 });
    assert_eq!(l.cells[5].x, 404);
    assert_eq!((l.cells[6].x, l.cells[6].y), (4, 84));
    assert_eq!(l.height, 4 + 80 + 62 + 4);
    // the space under a short cell is empty
    assert_eq!(l.at(10, 60), Some(0));
    assert_eq!(l.at(10, 70), None);
}

#[test]
fn keys() {
    let l = Layout::flow(GridSize::Small, 250, &[62; 8]); // 3 columns: 0 1 2 / 3 4 5 / 6 7
    assert_eq!(l.vertical(1, true), Some(4));
    assert_eq!(l.vertical(4, false), Some(1));
    assert_eq!(l.vertical(5, true), Some(7)); // no third column in the last row
    assert_eq!(l.vertical(6, true), None);
    assert_eq!(l.page(0, true, 1000), Some(6));
    assert_eq!(l.page(0, true, 70), Some(3));
}

#[test]
fn band() {
    let l = Layout::flow(GridSize::Small, 250, &[62; 8]);
    let touched: Vec<usize> = l.touched(&Area::between(100, 70, 10, 10)).collect();
    assert_eq!(touched, vec![0, 1, 3, 4]);
}
