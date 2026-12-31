//! The `.trashinfo` file of one trashed item, as the freedesktop.org Trash specification 1.0 defines it:
//!
//! ```text
//! [Trash Info]
//! Path=<original path, percent-encoded>
//! DeletionDate=YYYY-MM-DDThh:mm:ss
//! ```
//!
//! Dates are local time, kept here as seconds since 1970-01-01 00:00:00 of that local time (`u32`).
//! This is the reading side; the kernel writes the file (lib/trashinfo.c).

use alloc::string::String;
use alloc::vec::Vec;

const HEADER: &str = "[Trash Info]";
const SECS_PER_DAY: i64 = 86_400;

/// The path and the deletion date in an info file. Each is `None` when it is missing or damaged; both are
/// `None` when the file does not start with the header. Of a repeated key the first one counts, and other
/// keys are ignored, as the specification asks.
pub fn parse(data: &[u8]) -> (Option<String>, Option<u32>) {
    let text = String::from_utf8_lossy(data);
    let mut lines = text.lines().map(|l| l.trim_end_matches('\r'));
    if lines.next() != Some(HEADER) {
        return (None, None);
    }
    let (mut path, mut date) = (None, None);
    let (mut seen_path, mut seen_date) = (false, false);
    for line in lines {
        if let Some(v) = line.strip_prefix("Path=") {
            if !seen_path {
                path = decode_path(v).filter(|p| !p.is_empty());
                seen_path = true;
            }
        } else if let Some(v) = line.strip_prefix("DeletionDate=") {
            if !seen_date {
                date = parse_date(v);
                seen_date = true;
            }
        }
    }
    (path, date)
}

/// Undo the percent-encoding of a path. `None` for a broken escape or a result that is not UTF-8.
pub fn decode_path(text: &str) -> Option<String> {
    let b = text.as_bytes();
    let mut out = Vec::with_capacity(b.len());
    let mut i = 0;
    while i < b.len() {
        if b[i] == b'%' {
            let hi = (*b.get(i + 1)? as char).to_digit(16)?;
            let lo = (*b.get(i + 2)? as char).to_digit(16)?;
            out.push((hi * 16 + lo) as u8);
            i += 3;
        } else {
            out.push(b[i]);
            i += 1;
        }
    }
    String::from_utf8(out).ok()
}

/// Read `YYYY-MM-DDThh:mm:ss`. `None` for any other shape, a date that does not exist, or a time outside
/// 1970..2106 (what 32 bits hold).
pub fn parse_date(text: &str) -> Option<u32> {
    let b = text.as_bytes();
    if b.len() != 19 || b[4] != b'-' || b[7] != b'-' || b[10] != b'T' || b[13] != b':' || b[16] != b':' {
        return None;
    }
    let num = |from: usize, to: usize| -> Option<i64> {
        b[from..to]
            .iter()
            .try_fold(0i64, |n, &c| c.is_ascii_digit().then(|| n * 10 + (c - b'0') as i64))
    };
    let (y, m, d) = (num(0, 4)?, num(5, 7)?, num(8, 10)?);
    let (hh, mm, ss) = (num(11, 13)?, num(14, 16)?, num(17, 19)?);
    if y < 1970 || !(1..=12).contains(&m) || d < 1 || d > days_in_month(y, m) || hh > 23 || mm > 59 || ss > 59 {
        return None;
    }
    u32::try_from(days_from_civil(y, m, d) * SECS_PER_DAY + hh * 3600 + mm * 60 + ss).ok()
}

fn days_in_month(y: i64, m: i64) -> i64 {
    match m {
        2 if y % 4 == 0 && (y % 100 != 0 || y % 400 == 0) => 29,
        2 => 28,
        4 | 6 | 9 | 11 => 30,
        _ => 31,
    }
}

/// Days since 1970-01-01 of a date in the Gregorian calendar (years from 1970 on).
fn days_from_civil(y: i64, m: i64, d: i64) -> i64 {
    let y = if m <= 2 { y - 1 } else { y };
    let (era, yoe) = (y / 400, y % 400);
    let doy = (153 * (if m > 2 { m - 3 } else { m + 9 }) + 2) / 5 + d - 1;
    era * 146_097 + yoe * 365 + yoe / 4 - yoe / 100 + doy - 719_468
}
