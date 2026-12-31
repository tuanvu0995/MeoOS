//! Where occurrences go in the views, without any drawing: lanes of a week row in the month view, and columns
//! of overlapping events in a day column of the week and day views.

use crate::date::DAY;
use crate::recur::Occurrence;
use alloc::vec::Vec;

/// An occurrence placed in a week row of the month view.
#[derive(Clone, Copy, PartialEq, Eq, Debug)]
pub struct Bar {
    /// Index into the occurrence list that was laid out.
    pub occ: usize,
    /// First and last day column, 0 to 6.
    pub first: u8,
    pub last: u8,
    /// Line inside the cells, 0 at the top; the same in every cell the bar crosses.
    pub lane: u8,
    /// The occurrence began before this week, or goes on after it.
    pub from_before: bool,
    pub to_after: bool,
}

/// True for an occurrence that the month view draws as a filled bar: a whole-day event, or one that crosses
/// midnight into a later day.
pub fn is_bar(o: &Occurrence) -> bool {
    o.all_day || last_day(o) > o.start.div_euclid(DAY)
}

/// The last day an occurrence touches: an end at midnight belongs to the day before.
fn last_day(o: &Occurrence) -> i64 {
    (o.end - 1).max(o.start).div_euclid(DAY)
}

/// Places the occurrences that touch the seven days from `week_start` (local seconds at midnight). Bars come
/// first, the longest on top, then timed events by start. Lanes above 250 are not given out: such an
/// occurrence is left out (the cell counts it as "more").
pub fn week_bars(occs: &[Occurrence], week_start: i64) -> Vec<Bar> {
    let day0 = week_start.div_euclid(DAY);
    let mut items: Vec<(usize, i64, i64)> = occs
        .iter()
        .enumerate()
        .map(|(i, o)| (i, o.start.div_euclid(DAY) - day0, last_day(o) - day0))
        .filter(|&(_, a, b)| b >= 0 && a <= 6)
        .collect();
    items.sort_by_key(|&(i, a, b)| (!is_bar(&occs[i]), a.max(0), a - b, occs[i].start, i));
    // per lane, a bit for every day that is taken
    let mut lanes: Vec<u8> = Vec::new();
    let mut out = Vec::with_capacity(items.len());
    for (occ, a, b) in items {
        let (first, last) = (a.max(0) as u8, b.min(6) as u8);
        let mask = (first..=last).fold(0u8, |m, d| m | 1 << d);
        let lane = match lanes.iter().position(|taken| taken & mask == 0) {
            Some(l) => l,
            None if lanes.len() < 250 => {
                lanes.push(0);
                lanes.len() - 1
            }
            None => continue,
        };
        lanes[lane] |= mask;
        out.push(Bar {
            occ,
            first,
            last,
            lane: lane as u8,
            from_before: a < 0,
            to_after: b > 6,
        });
    }
    out
}

/// A timed event placed in a day column.
#[derive(Clone, Copy, PartialEq, Eq, Debug)]
pub struct Block {
    pub occ: usize,
    /// Seconds after the day's midnight where the block starts and ends, cut to the day.
    pub top: i32,
    pub bottom: i32,
    /// Its column among the events it overlaps, and how many columns that group has.
    pub column: u8,
    pub columns: u8,
}

/// Places the occurrences that are not bars (see [`is_bar`]) and touch the day starting at `day_start` (local seconds). An event shorter
/// than `min_secs` is laid out as if it lasted that long, so that its block has room for a line of text.
pub fn day_blocks(occs: &[Occurrence], day_start: i64, min_secs: i32) -> Vec<Block> {
    let mut out: Vec<Block> = occs
        .iter()
        .enumerate()
        .filter(|(_, o)| !is_bar(o))
        .filter(|(_, o)| o.start < day_start + DAY && (o.end > day_start || o.start >= day_start))
        .map(|(occ, o)| {
            let top = (o.start - day_start).clamp(0, DAY - 1) as i32;
            let bottom = ((o.end - day_start).clamp(0, DAY) as i32)
                .max(top + min_secs)
                .min(DAY as i32);
            Block {
                occ,
                top: top.min(bottom - min_secs).max(0),
                bottom,
                column: 0,
                columns: 1,
            }
        })
        .collect();
    out.sort_by_key(|b| (b.top, -b.bottom, b.occ));
    // a group is a run of blocks that overlap, directly or through others; its columns are filled greedily
    let mut group_start = 0;
    let mut group_end = 0i32;
    let mut ends: Vec<i32> = Vec::new();
    for i in 0..out.len() {
        if out[i].top >= group_end {
            let n = ends.len().clamp(1, 255) as u8;
            out[group_start..i].iter_mut().for_each(|b| b.columns = n);
            (group_start, group_end) = (i, 0);
            ends.clear();
        }
        let column = match ends.iter().position(|&e| e <= out[i].top) {
            Some(c) => c,
            None => {
                ends.push(0);
                ends.len() - 1
            }
        };
        ends[column] = out[i].bottom;
        out[i].column = column.min(255) as u8;
        group_end = group_end.max(out[i].bottom);
    }
    let n = ends.len().clamp(1, 255) as u8;
    out[group_start..].iter_mut().for_each(|b| b.columns = n);
    out
}
