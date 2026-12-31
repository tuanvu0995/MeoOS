//! The tags of `.m4a` files (the `ilst` box) in the form of `audiodec`.
use alloc::string::{String, ToString};

use audiodec::{Cover, Tags, MAX_COVER_BYTES, MAX_TAG_BYTES};
use c3container::mp4::Tag;

fn text(value: &[u8]) -> Option<String> {
    let mut text = core::str::from_utf8(value)
        .ok()?
        .trim_matches(|c: char| c == '\0' || c.is_whitespace());
    let mut end = text.len().min(MAX_TAG_BYTES);
    while !text.is_char_boundary(end) {
        end -= 1;
    }
    text = &text[..end];
    (!text.is_empty()).then(|| text.to_string())
}

/// `trkn` and `disk`: two bytes nothing, number, total.
fn pair(value: &[u8]) -> (Option<u16>, Option<u16>) {
    let at = |i: usize| match value.get(i..i + 2) {
        Some(b) => Some(u16::from_be_bytes([b[0], b[1]])).filter(|&n| n != 0),
        None => None,
    };
    (at(2), at(4))
}

pub(crate) fn from_mp4<'a>(list: impl IntoIterator<Item = Tag<'a>>) -> Tags {
    let mut t = Tags::default();
    for Tag { key, value, .. } in list {
        let slot = match &key {
            b"\xa9nam" => &mut t.title,
            b"\xa9ART" => &mut t.artist,
            b"aART" => &mut t.album_artist,
            b"\xa9alb" => &mut t.album,
            b"\xa9wrt" => &mut t.composer,
            b"\xa9gen" => &mut t.genre,
            b"\xa9day" => {
                let year = text(value).and_then(|d| d.get(..4)?.parse().ok()).filter(|&y| y != 0);
                t.year = t.year.or(year);
                continue;
            }
            b"trkn" => {
                (t.track, t.track_total) = pair(value);
                continue;
            }
            b"disk" => {
                (t.disc, t.disc_total) = pair(value);
                continue;
            }
            b"cpil" => {
                t.compilation = value.iter().any(|&b| b != 0);
                continue;
            }
            // the first picture is the front cover
            b"covr" if t.cover.is_none() && !value.is_empty() && value.len() <= MAX_COVER_BYTES => {
                t.cover = Some(Cover { data: value.to_vec() });
                continue;
            }
            _ => continue,
        };
        if slot.is_none() {
            *slot = text(value);
        }
    }
    t
}

#[cfg(test)]
mod tests {
    use super::*;

    #[test]
    fn odd_values() {
        assert_eq!(text(b" \0x y\0"), Some("x y".into()));
        assert_eq!((text(b"\xff"), text(b" ")), (None, None));
        assert_eq!(text("ạ".repeat(1000).as_bytes()).map(|t| t.len()), Some(1023));
        assert_eq!(pair(&[0, 0, 0, 3, 0, 12, 0, 0]), (Some(3), Some(12)));
        assert_eq!(
            (pair(&[0, 0, 0, 3]), pair(&[]), pair(&[0, 0, 0, 0])),
            ((Some(3), None), (None, None), (None, None))
        );
    }
}
