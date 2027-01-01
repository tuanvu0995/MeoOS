// Host test of the time zone picker's data (rust/c3apps/src/zonepick.rs) on the real table, which
// tools/zonepick-test.sh builds with tools/mktz.py. Usage: test_zonepick <table>
extern crate alloc;
#[path = "../../sdk/rust/meokit/src/tz.rs"]
mod tz;
#[path = "../../rust/c3apps/src/zonepick.rs"]
mod zonepick;

use zonepick::{current, offset_label, offset_text, position, row_label, rows};

fn main() {
    let data = std::fs::read(std::env::args().nth(1).expect("the table")).expect("read the table");
    let table = tz::Table::new(&data).expect("a table");
    let mut failed = 0;
    let mut check = |ok: bool, what: &str| {
        if !ok {
            println!("FAIL {}", what);
            failed += 1;
        }
    };
    const JULY: u32 = 1_784_116_800; // 2026-07-15 12:00 UTC
    const JANUARY: u32 = 1_800_014_400; // 2027-01-15 12:00 UTC

    check(offset_label(25_200) == "UTC+7" && offset_label(-12_600) == "UTC-3:30" && offset_label(0) == "UTC+0", "offset labels");

    check(offset_text(&table, "Europe/Berlin", JULY).as_deref() == Some("+02:00"), "offset text in summer");
    check(offset_text(&table, "Europe/Berlin", JANUARY).as_deref() == Some("+01:00"), "offset text in winter");
    check(offset_text(&table, "America/St_Johns", JANUARY).as_deref() == Some("-03:30"), "offset text with minutes");
    check(offset_text(&table, "+07:00", JULY).is_none(), "an offset is no zone name");

    let all = rows(&table, "", JULY);
    check(all.len() == table.city_count(), "an empty search gives every city");
    check(all.windows(2).all(|w| w[0].city.to_ascii_lowercase() <= w[1].city.to_ascii_lowercase()), "sorted by city");

    let berlin = rows(&table, "berl", JULY);
    // "berl" is also in the zone name, so the zone's other cities match; the city itself comes first
    check(berlin[0].city == "Berlin" && berlin.iter().all(|r| r.zone == "Europe/Berlin" && r.offset == "UTC+2"),
          "Berlin in summer");
    check(rows(&table, "berl", JANUARY)[0].offset == "UTC+1", "Berlin in winter");
    check(rows(&table, " VIET ", JULY).iter().any(|r| r.zone == "Asia/Ho_Chi_Minh"), "found by country, any case");
    check(rows(&table, "europe/", JULY).len() > 10, "found by zone name");
    check(rows(&table, "no such place", JULY).is_empty(), "no match");

    let c = current(&table, "Europe/Berlin", "").expect("a city of the zone");
    check(position(&all, Some(c)).is_some(), "the current city is in the list");
    check(current(&table, "Europe/Berlin", "Nowhere").map(|c| c.name) == current(&table, "Europe/Berlin", "").map(|c| c.name),
          "a remembered city of another zone is not taken");
    check(current(&table, "+07:00", "Berlin").is_none(), "a fixed offset names no city");
    check(row_label(&table, "Europe/Berlin", "Berlin", JULY) == "Berlin", "the row shows the city");
    check(row_label(&table, "+07:00", "", JULY) == "UTC+7", "an old fixed offset");
    check(row_label(&table, "-0330", "", JULY) == "UTC-3:30", "an offset without a colon");
    check(row_label(&table, "UTC", "", JULY) == "UTC+0", "UTC");
    check(row_label(&table, "garbage", "", JULY) == "UTC+0", "anything else counts as UTC");

    if failed > 0 {
        println!("zonepick-test: {} failed", failed);
        std::process::exit(1);
    }
    println!("zonepick-test: all ok ({} cities)", table.city_count());
}
