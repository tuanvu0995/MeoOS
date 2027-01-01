// Host test for the Rust time zone reader (rust/meokit/src/tz.rs). Run by tools/tz-test.py with the same
// table and vector file as tools/test_tz.c, where the vector lines are described.
// Usage: test_tz <table> <vectors>
#[path = "../sdk/rust/meokit/src/tz.rs"]
mod tz;

use tz::{DateTime, Table};

fn check_line(t: &Table, line: &str) -> Result<(), &'static str> {
    let (head, tail) = line.split_once('\t').unwrap_or((line, ""));
    let f: Vec<&str> = head.split(' ').collect();
    let num = |i: usize| f.get(i).and_then(|s| s.parse::<i64>().ok()).ok_or("unreadable vector");
    match f[0] {
        "U" => {
            let id = t.find_zone(f[1]).ok_or("zone not found")?;
            if t.zone_name(id) != Some(f[1]) {
                return Err("zone name does not round-trip");
            }
            let l = t.utc_to_local(id, num(2)? as u32).ok_or("conversion failed")?;
            let d = l.time;
            let have = [d.year as i64, d.month as i64, d.day as i64, l.weekday as i64, d.hour as i64, d.minute as i64,
                d.second as i64, l.utoff as i64, l.dst as i64];
            for (i, v) in have.iter().enumerate() {
                if *v != num(3 + i)? {
                    return Err("wrong local time");
                }
            }
            if l.abbr != f[12] {
                return Err("wrong abbreviation");
            }
        }
        "L" => {
            let d = DateTime {
                year: num(2)? as u16,
                month: num(3)? as u8,
                day: num(4)? as u8,
                hour: num(5)? as u8,
                minute: num(6)? as u8,
                second: num(7)? as u8,
            };
            let want = num(8)?;
            let got = t.find_zone(f[1]).and_then(|id| t.local_to_utc(id, &d));
            if got.map(|u| u as i64).unwrap_or(-1) != want {
                return Err("wrong UTC time");
            }
        }
        "X" => {
            if t.find_zone(f[1]).is_some() {
                return Err("found a name that is not in the table");
            }
        }
        "K" => {
            let c = t.city(num(1)? as usize).ok_or("no such city")?;
            if format!("{};{}", c.name, c.country) != tail || t.zone_name(c.zone) != Some(f[2]) {
                return Err("wrong city");
            }
        }
        "S" => {
            let query = head.splitn(3, ' ').nth(2).unwrap_or("");
            if t.search_cities(query).count() as i64 != num(1)? {
                return Err("wrong number of cities found");
            }
        }
        _ => return Err("unreadable vector"),
    }
    Ok(())
}

/// Every lookup on every zone and city; a damaged table must not make the reader panic.
fn exercise(t: &Table) {
    for z in 0..=t.zone_count() as u16 {
        if let Some(name) = t.zone_name(z) {
            let _ = t.find_zone(name);
        }
        for when in [0, 946_684_800, 1_500_000_000, 1_800_000_000, 2_240_611_200, u32::MAX] {
            if let Some(l) = t.utc_to_local(z, when) {
                let _ = t.local_to_utc(z, &l.time);
            }
        }
    }
    for i in 0..=t.city_count() {
        let _ = t.city(i);
    }
    let _ = (t.version(), t.search_cities("a").count());
}

fn main() {
    let args: Vec<String> = std::env::args().collect();
    let data = std::fs::read(&args[1]).expect("table");
    let vectors = std::fs::read_to_string(&args[2]).expect("vectors");
    let Some(t) = Table::new(&data) else {
        println!("FAIL: the table does not open");
        std::process::exit(1);
    };
    let (mut checks, mut fails) = (0u64, 0u64);
    let mut check = |ok: Result<(), &'static str>, what: &str| {
        checks += 1;
        if let Err(why) = ok {
            fails += 1;
            if fails <= 20 {
                println!("FAIL ({why}): {what}");
            }
        }
    };
    for line in vectors.lines() {
        check(check_line(&t, line), line);
    }

    // out-of-range arguments
    let feb30 = DateTime { year: 2026, month: 2, day: 30, hour: 0, minute: 0, second: 0 };
    check(t.local_to_utc(0, &feb30).map_or(Ok(()), |_| Err("accepted")), "30 February");
    check(t.utc_to_local(t.zone_count() as u16, 0).map_or(Ok(()), |_| Err("accepted")), "zone = count");
    check(t.find_zone("").map_or(Ok(()), |_| Err("found")), "empty name");

    // every truncated table is refused
    let mut cut = 0;
    while cut < data.len() {
        check(Table::new(&data[..cut]).map_or(Ok(()), |_| Err("opened")), "truncated table");
        cut += if cut < 4096 { 1 } else { 997 };
    }
    // damaged tables: whatever opens must be safe to use (an out-of-bounds read would panic)
    let mut seed: u32 = 12345;
    for round in 0..3000usize {
        let mut copy = data.clone();
        for _ in 0..1 + round % 4 {
            seed = seed.wrapping_mul(1_664_525).wrapping_add(1_013_904_223);
            let span = if round % 3 != 0 { copy.len() } else { 4096 }; // favour header and indexes
            let at = (seed >> 8) as usize % span;
            copy[at] ^= (1u8 << (seed & 7)) | (seed >> 24) as u8;
        }
        if let Some(bad) = Table::new(&copy) {
            exercise(&bad);
        }
        check(Ok(()), "damaged table");
    }

    println!("{checks} checks, {fails} failed");
    std::process::exit((fails != 0) as i32);
}
