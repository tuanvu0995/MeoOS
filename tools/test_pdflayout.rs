// Host test wrapper for the page layout of the PDF app (run by tools/test-input.sh).
extern crate alloc;
#[path = "../rust/c3apps/src/bin/pdf/layout.rs"]
mod layout;
use layout::*;

const A4: (u32, u32) = (59528, 84189);

#[test]
fn a_hundred_percent_is_96_pixels_per_inch() {
    let l = Layout::new(&[A4], 100);
    assert_eq!(l.pages, [(TOP, 794, 1122)]);
    assert_eq!((l.width, l.height), (794 + 2 * GAP, TOP + 1122 + TOP));
}

#[test]
fn pages_follow_each_other() {
    let l = Layout::new(&[A4; 3], 50);
    assert_eq!(l.pages[1].0, l.pages[0].0 + l.pages[0].2 + GAP);
    assert_eq!(l.current(0, 400), 0);
    assert_eq!(l.current(l.top_of(1), 400), 1);
    assert_eq!(l.current(l.height - 400, 400), 2);
    assert_eq!(l.current(l.height + 9999, 400), 2);
}

#[test]
fn fit_width_fills_the_area() {
    let zoom = fit_width(&[A4], 640);
    let l = Layout::new(&[A4], zoom);
    assert!(l.width <= 640 && l.width > 630, "{} at {}%", l.width, zoom);
    assert_eq!(fit_width(&[A4], 1), MIN_ZOOM);
}

#[test]
fn only_what_shows_is_drawn() {
    let l = Layout::new(&[A4; 100], 100);
    assert_eq!(l.visible(0, 0, 900, 400), [(0, 0, 0), (0, 1, 0)]);
    let at = l.top_of(50);
    assert!(l.visible(at, 0, 900, 400).iter().all(|t| t.0 == 50));
    // wider than the view: the right part only after panning
    let wide = Layout::new(&[A4], 200);
    assert!(wide.visible(0, 0, 500, 300).iter().all(|t| t.1 == 0));
    assert!(wide.visible(0, 10_000, 500, 300).iter().any(|t| t.1 > 1));
}

#[test]
fn real_pixels_follow_the_interface_size() {
    let l = Layout::new(&[A4; 3], 100);
    assert_eq!(l.at_percent(100).pages, l.pages);
    for percent in [90, 125, 150] {
        let r = l.at_percent(percent);
        for (page, got) in l.pages.iter().zip(&r.pages) {
            assert_eq!(*got, (real(page.0, percent), real(page.1, percent), real(page.2, percent)));
            // the page as the helper draws it is the page of the layout, to the pixel at its edge
            let drawn = (i64::from(A4.0) * i64::from(real_scale(100, percent)) + 50_000) / 100_000;
            assert!((drawn - i64::from(got.1)).abs() <= 1, "{drawn} {} at {percent}%", got.1);
        }
    }
    assert_eq!(real_scale(100, 100), scale(100));
}

#[test]
fn zoom_steps() {
    assert_eq!((zoom_in(100), zoom_out(100)), (125, 90));
    assert_eq!((zoom_in(400), zoom_out(10)), (400, 10));
}

#[test]
fn paper_names() {
    assert_eq!(paper(A4), "A4, 210 x 297 mm");
    assert_eq!(paper((A4.1, A4.0)), "A4, 297 x 210 mm");
    assert_eq!(paper((10000, 20000)), "35 x 71 mm");
}
