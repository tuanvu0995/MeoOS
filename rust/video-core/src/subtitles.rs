//! The subtitles of a film: the text tracks of its file, whose packets come in while it plays, and one file of their
//! own.

use crate::compose::compose;
use crate::label::language;
use alloc::format;
use alloc::string::String;
use alloc::vec::Vec;
use c3container::subtitle::{self, packet_text, Cue};
use c3container::{Codec, Kind, Packet, Track};

/// Most subtitles kept of one track; films have about 1500.
const MAX_CUES: usize = 20_000;
/// How long a subtitle shows whose file does not say.
const USUAL: i64 = 3_000_000;

/// Which subtitles are shown.
#[derive(Clone, Copy, Debug, PartialEq, Eq)]
pub enum Choice {
    Off,
    /// An index into `Subtitles::labels`.
    Track(usize),
}

struct Text {
    /// The track in the film's file; `None` for the subtitle file.
    track: Option<usize>,
    codec: Codec,
    label: String,
    /// Sorted by start.
    cues: Vec<Cue>,
}

pub struct Subtitles {
    texts: Vec<Text>,
    pub choice: Choice,
}

/// Whether a track holds text, not pictures.
fn is_text(t: &Track) -> bool {
    let text = matches!(t.codec, Codec::SubRip | Codec::WebVtt | Codec::Ass | Codec::MovText);
    t.kind == Kind::Subtitle && text && !t.encrypted
}

impl Subtitles {
    /// The text tracks of a file. The one that its author marked is chosen.
    pub fn new(tracks: &[Track]) -> Subtitles {
        let mut texts = Vec::new();
        for (i, t) in tracks.iter().enumerate().filter(|(_, t)| is_text(t)) {
            let label = if !t.name.is_empty() {
                t.name.clone()
            } else {
                language(&t.language).map_or_else(|| format!("Track {}", texts.len() + 1), String::from)
            };
            texts.push(Text { track: Some(i), codec: t.codec, label, cues: Vec::new() });
        }
        let marked = |t: &Text| t.track.is_some_and(|i| tracks[i].default);
        let choice = texts.iter().position(marked).map_or(Choice::Off, Choice::Track);
        Subtitles { texts, choice }
    }

    /// Whether the packets of this track belong here.
    pub fn wants(&self, track: usize) -> bool {
        self.texts.iter().any(|t| t.track == Some(track))
    }

    /// The names for the menu, in the order `Choice::Track` counts them.
    pub fn labels(&self) -> impl Iterator<Item = &str> {
        self.texts.iter().map(|t| t.label.as_str())
    }

    /// Use the content of a .srt or .vtt file and choose it, in place of an earlier one. False when there is no
    /// subtitle in it.
    pub fn add_file(&mut self, name: &str, content: &[u8]) -> bool {
        let mut cues = subtitle::parse(content);
        for cue in &mut cues {
            cue.text = compose(&cue.text).into_owned();
        }
        if cues.is_empty() {
            return false;
        }
        self.texts.retain(|t| t.track.is_some());
        self.texts.push(Text { track: None, codec: Codec::SubRip, label: String::from(name), cues });
        self.choice = Choice::Track(self.texts.len() - 1);
        true
    }

    /// Take a packet of a text track. After a jump the same ones come again.
    pub fn add(&mut self, p: &Packet) {
        let Some(t) = self.texts.iter_mut().find(|t| t.track == Some(p.track)) else {
            return;
        };
        let text = compose(&packet_text(t.codec, &p.data)).into_owned();
        let end = p.time.saturating_add(if p.duration > 0 { p.duration } else { USUAL });
        let at = t.cues.partition_point(|c| c.start < p.time);
        let known = t.cues[at..].iter().take_while(|c| c.start == p.time).any(|c| c.text == text);
        if !text.is_empty() && !known && t.cues.len() < MAX_CUES {
            t.cues.insert(at, Cue { start: p.time, end, text });
        }
    }

    /// The lines to show at `time`, from top to bottom.
    pub fn lines(&self, time: i64) -> Vec<&str> {
        let Choice::Track(i) = self.choice else {
            return Vec::new();
        };
        let cues = self.texts.get(i).map_or(&[][..], |t| &t.cues);
        subtitle::at(cues, time).flat_map(|c| c.text.lines()).collect()
    }

    /// When the lines change next after `time`, if that is known.
    pub fn next_change(&self, time: i64) -> Option<i64> {
        let Choice::Track(i) = self.choice else {
            return None;
        };
        let cues = &self.texts.get(i)?.cues;
        let begins = cues.get(cues.partition_point(|c| c.start <= time)).map(|c| c.start);
        subtitle::at(cues, time).map(|c| c.end).chain(begins).min()
    }
}
