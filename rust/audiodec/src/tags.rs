//! Song information from ID3v1, ID3v2, APEv2, Vorbis comments and WAV INFO, in one form.
use alloc::string::{String, ToString};
use alloc::vec::Vec;

use symphonia_core::meta::well_known::METADATA_ID_ID3V1;
use symphonia_core::meta::{Metadata, MetadataRevision, StandardTag, StandardVisualKey, Visual};

use crate::{MAX_COVER_BYTES, MAX_TAG_BYTES};

#[derive(Clone, Debug, PartialEq, Eq)]
pub struct Cover {
    /// The file as embedded, usually JPEG or PNG. Decoding it is the caller's business.
    pub data: Vec<u8>,
}

/// What a file says about itself. Texts are trimmed and never empty; numbers are never 0.
#[derive(Clone, Debug, Default, PartialEq, Eq)]
pub struct Tags {
    pub title: Option<String>,
    pub artist: Option<String>,
    pub album: Option<String>,
    pub album_artist: Option<String>,
    pub composer: Option<String>,
    pub genre: Option<String>,
    pub year: Option<u16>,
    pub track: Option<u16>,
    pub track_total: Option<u16>,
    pub disc: Option<u16>,
    pub disc_total: Option<u16>,
    /// The album has songs of several artists.
    pub compilation: bool,
    pub cover: Option<Cover>,
}

/// Puts the first text into `slot`. A file can name several artists: they are joined.
fn text(slot: &mut Option<String>, value: &str, join: bool) {
    // some programs separate several values by NUL inside one field
    for part in value.split('\0').map(str::trim).filter(|p| !p.is_empty()) {
        match slot {
            None => *slot = Some(cut(part)),
            Some(s) if join && s.len() + part.len() + 2 <= MAX_TAG_BYTES && !s.split(", ").any(|p| p == part) => {
                s.push_str(", ");
                s.push_str(part);
            }
            Some(_) => {}
        }
    }
}

fn cut(s: &str) -> String {
    let mut end = s.len().min(MAX_TAG_BYTES);
    while !s.is_char_boundary(end) {
        end -= 1;
    }
    s[..end].to_string()
}

fn number(slot: &mut Option<u16>, value: u64) {
    if slot.is_none() {
        *slot = u16::try_from(value).ok().filter(|&n| n != 0);
    }
}

/// The year of "2024", "2024-05-01" and the like.
fn year(date: &str) -> u64 {
    date.trim().get(..4).and_then(|y| y.parse().ok()).unwrap_or(0)
}

impl Tags {
    /// Takes over what `other` has and `self` has not.
    fn fill_from(&mut self, other: Tags) {
        macro_rules! fill {
            ($($field:ident)*) => { $(if self.$field.is_none() { self.$field = other.$field; })* };
        }
        fill!(title artist album album_artist composer genre year track track_total disc disc_total cover);
        self.compilation |= other.compilation;
    }

    fn from_revision(rev: MetadataRevision) -> Tags {
        let mut t = Tags::default();
        let mut recorded = None;
        let per_track = rev.per_track.into_iter().map(|t| t.metadata);
        let mut covers = Vec::new();
        for container in core::iter::once(rev.media).chain(per_track) {
            covers.extend(container.visuals);
            for tag in container.tags.into_iter().filter_map(|t| t.std) {
                match tag {
                    StandardTag::TrackTitle(v) => text(&mut t.title, &v, false),
                    StandardTag::Artist(v) => text(&mut t.artist, &v, true),
                    StandardTag::Album(v) => text(&mut t.album, &v, false),
                    StandardTag::AlbumArtist(v) => text(&mut t.album_artist, &v, true),
                    StandardTag::Composer(v) => text(&mut t.composer, &v, true),
                    StandardTag::Genre(v) => text(&mut t.genre, &v, false),
                    StandardTag::ReleaseYear(v) => number(&mut t.year, u64::from(v)),
                    StandardTag::ReleaseDate(v) => number(&mut t.year, year(&v)),
                    StandardTag::RecordingYear(v) => number(&mut recorded, u64::from(v)),
                    StandardTag::RecordingDate(v) => number(&mut recorded, year(&v)),
                    StandardTag::TrackNumber(v) => number(&mut t.track, v),
                    StandardTag::TrackTotal(v) => number(&mut t.track_total, v),
                    StandardTag::DiscNumber(v) => number(&mut t.disc, v),
                    StandardTag::DiscTotal(v) => number(&mut t.disc_total, v),
                    StandardTag::CompilationFlag(v) => t.compilation = v,
                    _ => {}
                }
            }
        }
        t.year = t.year.or(recorded);
        t.cover = pick_cover(covers);
        t
    }

    /// All tag blocks of a file as one. ID3v1 comes last: it cuts texts at 30 characters.
    pub(crate) fn collect(mut metadata: Metadata) -> Tags {
        let mut all = Tags::default();
        let mut last = Tags::default();
        loop {
            // `pop` leaves the newest block in place
            let rev = metadata.pop();
            let is_newest = rev.is_none();
            let Some(rev) = rev.or_else(|| metadata.current().cloned()) else {
                break;
            };
            let is_id3v1 = rev.info.metadata == METADATA_ID_ID3V1;
            let tags = Tags::from_revision(rev);
            if is_id3v1 {
                last.fill_from(tags);
            } else {
                all.fill_from(tags);
            }
            if is_newest {
                break;
            }
        }
        all.fill_from(last);
        all
    }
}

/// The front cover, or else the first picture.
fn pick_cover(covers: Vec<Visual>) -> Option<Cover> {
    let mut covers: Vec<Visual> = covers
        .into_iter()
        .filter(|v| !v.data.is_empty() && v.data.len() <= MAX_COVER_BYTES)
        .collect();
    let front = covers
        .iter()
        .position(|v| v.usage == Some(StandardVisualKey::FrontCover))
        .unwrap_or(0);
    (front < covers.len()).then(|| Cover {
        data: covers.swap_remove(front).data.into_vec(),
    })
}

#[cfg(test)]
mod tests {
    use super::*;

    #[test]
    fn texts() {
        let mut slot = None;
        text(&mut slot, "  \0 ", true);
        assert_eq!(slot, None);
        text(&mut slot, " One\0Two ", true);
        text(&mut slot, "Two", true);
        assert_eq!(slot.as_deref(), Some("One, Two"));
        text(&mut slot, "Three", false);
        assert_eq!(slot.as_deref(), Some("One, Two"));
        assert_eq!(cut(&"\u{1ea1}".repeat(1000)).len(), 1023);
    }

    #[test]
    fn numbers() {
        assert_eq!(
            (year("2024-05-01"), year(" 1999"), year("99"), year("\u{1ea1}\u{1ea1}")),
            (2024, 1999, 0, 0)
        );
        let mut slot = None;
        number(&mut slot, 0);
        number(&mut slot, 70_000);
        assert_eq!(slot, None);
    }
}
