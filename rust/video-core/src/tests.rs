//! The player on the small clips of `c3container`, with a decoder that makes a tiny picture out of every packet, so
//! that it shows which packet it came from.

use crate::label;
use crate::player::{Decode, Player, Refusal, Trouble};
use crate::subtitles::{Choice, Subtitles};
use c3container::{Codec, Packet, Track};
use c3video::{Matrix, Picture, Plane, Samples};

/// VP8, Opus and one subtitle: 20 pictures 100 ms apart, a key frame every 500 ms, "Hi" from 0.5 s to 1 s.
const INDEXED: &[u8] = include_bytes!("../../c3container/tests/data/indexed.mkv");
/// The same pictures without an index or a length.
const LIVE: &[u8] = include_bytes!("../../c3container/tests/data/live.webm");
const SONG: &[u8] = include_bytes!("../../c3container/tests/data/song.m4a");
const MS: i64 = 1000;

struct Fake {
    waiting: Option<i64>,
    pixels: [u8; 4],
    /// Packets refused, by number.
    bad: fn(u32) -> bool,
    count: u32,
    flushed: u32,
}

/// A decoder that refuses the packets that `bad` names.
fn fake(bad: fn(u32) -> bool) -> Fake {
    Fake { waiting: None, pixels: [0; 4], bad, count: 0, flushed: 0 }
}

impl Decode for Fake {
    fn send(&mut self, _: &[u8], time: i64) -> Result<(), Trouble> {
        self.count += 1;
        if (self.bad)(self.count) {
            return Err(Trouble::Damaged);
        }
        self.waiting = Some(time);
        Ok(())
    }

    fn next(&mut self) -> Result<Option<(i64, Picture<'_>)>, Trouble> {
        let Some(time) = self.waiting.take() else { return Ok(None) };
        self.pixels = [(time / 100_000) as u8; 4];
        let luma = Plane { samples: Samples::Bits8(&self.pixels), stride: 2 };
        let picture = Picture {
            width: 2,
            height: 2,
            luma,
            chroma: None,
            half_width: true,
            half_height: true,
            matrix: Matrix::Bt601,
            full_range: true,
        };
        Ok(Some((time, picture)))
    }

    fn flush(&mut self) {
        self.waiting = None;
        self.flushed += 1;
    }
}

type Film = Player<&'static [u8], Fake>;

fn film(file: &'static [u8]) -> Film {
    Player::open(file, |_| Some(fake(|_| false))).ok().unwrap()
}

/// The number of the picture that is shown, which its brightness tells too.
fn shown(p: &Film) -> i64 {
    let f = p.frame().unwrap();
    let Samples::Bits8(s) = f.picture().luma.samples else { panic!() };
    assert_eq!(i64::from(s[0]), f.time / 100_000);
    f.time / 100_000
}

fn fill(p: &mut Film, real: i64) {
    while p.wants_step() && !(p.is_seeking() && p.update(real)) {
        p.step(real);
    }
    p.update(real);
}

#[test]
fn opens_on_the_first_picture() {
    let mut p = film(INDEXED);
    assert!(!p.is_ready());
    fill(&mut p, 0);
    assert!(p.is_ready() && !p.is_playing() && !p.is_seeking());
    assert_eq!((shown(&p), p.position(5_000 * MS), p.size()), (0, 0, (64, 48)));
    assert_eq!(p.wait(0), None, "nothing to do while paused");
    assert!((1_990 * MS..2_100 * MS).contains(&p.duration()));
    let mut live = film(LIVE);
    fill(&mut live, 0);
    assert!((1_900 * MS..=2_000 * MS).contains(&live.duration()), "measured");
}

#[test]
fn every_picture_is_shown_at_its_time() {
    let mut p = film(INDEXED);
    fill(&mut p, 0);
    p.play(1_000 * MS);
    for ms in 0..1_950 {
        let real = (1_000 + ms) * MS;
        while p.wants_step() {
            p.step(real);
        }
        p.update(real);
        // up to 8 ms early, so that it is on the screen in time
        assert_eq!(shown(&p), (ms + 8) / 100, "{ms}");
        assert_eq!(p.position(real), ms * MS);
    }
    assert_eq!((p.shown_count, p.dropped_count), (20, 0));
    assert!(p.is_playing());
    p.update(3_200 * MS);
    assert!(!p.is_playing(), "stops at the end");
    assert_eq!((p.position(9_000 * MS), shown(&p)), (p.duration(), 19));
    p.play(10_000 * MS);
    fill(&mut p, 10_000 * MS);
    assert_eq!((shown(&p), p.position(10_100 * MS)), (0, 100 * MS), "and begins again");
}

#[test]
fn waits_until_something_changes() {
    let mut p = film(INDEXED);
    p.subtitles.choice = Choice::Off;
    fill(&mut p, 0);
    p.play(0);
    fill(&mut p, 0);
    assert_eq!(p.wait(0), Some(92 * MS));
    assert_eq!(p.wait(90 * MS), Some(2 * MS));
    assert_eq!(p.wait(150 * MS), Some(0));
    p.pause(150 * MS);
    assert_eq!((p.wait(150 * MS), p.position(900 * MS)), (None, 150 * MS));
}

#[test]
fn late_pictures_are_dropped() {
    let mut p = film(INDEXED);
    fill(&mut p, 0);
    p.play(0);
    fill(&mut p, 0);
    // the program was away for half a second
    p.update(550 * MS);
    assert_eq!((shown(&p), p.dropped_count, p.position(550 * MS)), (5, 4, 550 * MS));
}

#[test]
fn a_decoder_that_is_far_behind_goes_on_at_a_key_frame() {
    let mut p = film(INDEXED);
    fill(&mut p, 0);
    p.play(0);
    for _ in 0..2 {
        p.step(0); // up to picture 4 or so
    }
    let at = 1_450 * MS;
    p.update(at);
    p.step(at);
    p.update(at);
    assert!(shown(&p) % 5 == 0 && shown(&p) >= 5, "{}", shown(&p));
    assert!(p.is_playing() && !p.is_seeking());
    assert_eq!(p.position(at), at, "the clock did not wait");
    assert_eq!(p.shown_count + p.dropped_count, shown(&p) as u32 + 1);
}

#[test]
fn jumps() {
    let mut p = film(INDEXED);
    fill(&mut p, 0);
    p.seek(1_270 * MS, true, 0);
    assert!(p.is_seeking());
    assert_eq!(p.position(0), 1_270 * MS);
    fill(&mut p, 10 * MS);
    assert_eq!((shown(&p), p.position(999 * MS)), (12, 1_270 * MS));
    p.seek(1_270 * MS, false, 20 * MS);
    fill(&mut p, 30 * MS);
    assert_eq!((shown(&p), p.position(999 * MS)), (10, 1_000 * MS), "the key frame before");
    p.seek(-5, true, 0);
    fill(&mut p, 40 * MS);
    assert_eq!((shown(&p), p.position(0)), (0, 0));
    p.seek(i64::MAX, true, 0);
    fill(&mut p, 50 * MS);
    assert_eq!((shown(&p), p.position(0)), (19, p.duration()));
}

#[test]
fn a_jump_while_playing_goes_on_from_there() {
    let mut p = film(INDEXED);
    fill(&mut p, 0);
    p.play(0);
    p.seek(700 * MS, true, 100 * MS);
    assert_eq!(p.wait(100 * MS), Some(0));
    fill(&mut p, 300 * MS);
    assert_eq!((shown(&p), p.position(350 * MS)), (7, 750 * MS), "the time of the search does not count");
    p.seek(200 * MS, true, 400 * MS);
    p.pause(410 * MS);
    fill(&mut p, 500 * MS);
    assert_eq!((shown(&p), p.position(900 * MS), p.is_playing()), (2, 200 * MS, false));
}

#[test]
fn a_long_search_ends_where_it_got_to() {
    let mut p = film(INDEXED);
    fill(&mut p, 0);
    p.seek(1_450 * MS, true, 100 * MS);
    p.step(200 * MS);
    p.step(300 * MS);
    assert!(!p.update(400 * MS));
    assert!(p.update(1_700 * MS));
    assert_eq!((shown(&p), p.position(0)), (11, 1_100 * MS));
}

#[test]
fn damaged_packets_cost_only_themselves() {
    let mut p = Player::open(INDEXED, |_| Some(fake(|n| n % 3 == 0))).ok().unwrap();
    fill(&mut p, 0);
    p.play(0);
    for ms in 0..2_200 {
        fill(&mut p, ms * MS);
    }
    assert_eq!((p.shown_count, p.is_playing()), (14, false));
    let mut p = Player::open(INDEXED, |_| Some(fake(|_| true))).ok().unwrap();
    while !p.is_ready() {
        p.step(0);
    }
    p.update(0);
    assert!(p.frame().is_none(), "nothing in it can be shown");
}

#[test]
fn files_that_cannot_be_played() {
    let open = |f: &'static [u8]| Player::open(f, |_| None::<Fake>).err();
    assert_eq!(open(INDEXED), Some(Refusal::NoDecoder(Codec::Vp8)));
    assert_eq!(open(SONG), Some(Refusal::Unsupported));
    assert_eq!(open(b"just text"), Some(Refusal::Unsupported));
}

#[test]
fn subtitles_of_the_file_and_beside_it() {
    let mut p = film(INDEXED);
    let mut lines = Vec::new();
    assert_eq!(p.subtitles.choice, Choice::Off, "its author did not mark them");
    p.subtitles.choice = Choice::Track(0);
    fill(&mut p, 0);
    p.play(0);
    for ms in (0..1_900).step_by(50) {
        fill(&mut p, ms * MS);
        if !p.subtitles.lines(p.position(ms * MS)).is_empty() {
            lines.push(ms);
        }
    }
    assert_eq!((lines[0], *lines.last().unwrap()), (500, 950));
    // the same packet after a jump is not a second one
    p.seek(0, true, 0);
    for ms in 0..700 {
        fill(&mut p, ms * MS);
    }
    assert_eq!(p.subtitles.lines(600 * MS), ["Hi"]);
    assert_eq!(p.subtitles.next_change(0), Some(500 * MS));
    assert_eq!(p.subtitles.next_change(600 * MS), Some(1_000 * MS));

    assert!(!p.subtitles.add_file("empty.srt", b"nothing"));
    assert!(p.subtitles.add_file("a.srt", b"1\n00:00:00,100 --> 00:00:00,300\nOne\nTwo\n"));
    assert_eq!(p.subtitles.labels().last(), Some("a.srt"));
    assert_eq!(p.subtitles.lines(200 * MS), ["One", "Two"]);
    assert!(p.subtitles.add_file("b.srt", b"1\n00:00:00,100 --> 00:00:00,300\nThree\n"));
    assert_eq!(p.subtitles.labels().count(), 2, "one file at a time");
    p.subtitles.choice = Choice::Off;
    assert!(p.subtitles.lines(200 * MS).is_empty() && p.subtitles.next_change(0).is_none());
}

#[test]
fn names_of_tracks() {
    let track = |language: &str, name: &str, codec, default| Track {
        id: 1,
        kind: c3container::Kind::Subtitle,
        codec,
        config: Vec::new(),
        language: language.into(),
        name: name.into(),
        default,
        encrypted: false,
        preroll: 0,
    };
    let tracks = [
        track("eng", "", Codec::SubRip, false),
        track("vi", "", Codec::WebVtt, true),
        track("eng", "Songs", Codec::Ass, true),
        track("", "", Codec::MovText, false),
        track("eng", "", Codec::Unknown, false),
    ];
    let mut s = Subtitles::new(&tracks);
    assert_eq!(s.labels().collect::<Vec<_>>(), ["English", "Vietnamese", "Songs", "Track 4"]);
    assert_eq!(s.choice, Choice::Track(1));
    assert!(s.wants(3) && !s.wants(4));
    // packets out of order, one without a length
    for (time, duration, text) in [(2_000, 500, "b"), (1_000, 0, "a"), (1_000, 0, "a")] {
        let data = text.into();
        s.add(&Packet { track: 1, time: time * MS, duration: duration * MS, data, ..Packet::default() });
    }
    assert_eq!(s.lines(2_100 * MS), ["a", "b"]);
    assert_eq!(s.lines(3_999 * MS), ["a"]);
}

#[test]
fn labels() {
    assert_eq!(label::clock(5_900_999_999), "01:38:20");
    assert_eq!(label::clock(-5), "00:00:00");
    let names = ["ger", "pt-BR", "und"].map(label::language);
    assert_eq!(names, [Some("German"), Some("Portuguese"), None]);
}

/// Like a decoder that reorders pictures: it gives each one only when the next packet arrives, the last at the end.
struct Late {
    inner: Fake,
    held: Option<i64>,
    /// Lost after this many packets.
    lost_after: u32,
}

impl Decode for Late {
    fn send(&mut self, packet: &[u8], time: i64) -> Result<(), Trouble> {
        if self.inner.count >= self.lost_after {
            return Err(Trouble::Gone);
        }
        if let Some(before) = self.held.replace(time) {
            self.inner.send(packet, before)?;
        } else {
            self.inner.count += 1;
        }
        Ok(())
    }

    fn next(&mut self) -> Result<Option<(i64, Picture<'_>)>, Trouble> {
        self.inner.next()
    }

    fn flush(&mut self) {
        self.held = None;
        self.inner.flush();
    }

    fn end(&mut self) -> Result<(), Trouble> {
        if let Some(last) = self.held.take() {
            self.inner.send(&[], last)?;
        }
        Ok(())
    }
}

/// Play the film with a `Late` decoder; the time of the last picture shown, how many were shown, and whether the film
/// still plays.
fn play_late(lost_after: u32) -> (i64, u32, bool) {
    let late = Late { inner: fake(|_| false), held: None, lost_after };
    let mut p = Player::open(INDEXED, |_| Some(late)).ok().unwrap();
    while !p.is_ready() {
        p.step(0);
    }
    p.update(0);
    p.play(0);
    for ms in 0..2_600 {
        while p.wants_step() {
            p.step(ms * MS);
        }
        p.update(ms * MS);
    }
    (p.frame().unwrap().time / 100_000, p.shown_count, p.is_playing())
}

#[test]
fn the_pictures_held_back_at_the_end_are_shown() {
    assert_eq!(play_late(u32::MAX), (19, 20, false));
}

#[test]
fn a_decoder_that_is_lost_stops_the_film() {
    let (last, shown, playing) = play_late(5);
    assert_eq!((last, shown, playing), (3, 4, false));
}
