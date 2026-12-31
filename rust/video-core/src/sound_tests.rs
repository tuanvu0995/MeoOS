//! The sound of a film with a stand-in for the loudspeaker: where each packet lands, and how the pictures follow
//! what is heard.

use crate::player::{Decode, Player, Trouble};
use crate::sound::{DecodeSound, Heard, Lost, Sound, Speaker, AHEAD_US};
use alloc::boxed::Box;
use alloc::rc::Rc;
use alloc::vec::Vec;
use c3container::Packet;
use c3video::{Matrix, Picture, Plane, Samples};
use core::cell::RefCell;

/// VP8, Opus (20 ms packets, the first 7 ms before the start) and one subtitle, 2 s.
const INDEXED: &[u8] = include_bytes!("../../c3container/tests/data/indexed.mkv");
const MS: i64 = 1000;
/// Frames in a millisecond at 48 kHz.
const PER_MS: u64 = 48;

#[derive(Default)]
struct Device {
    /// One value per frame that was accepted since the last flush; silence is 0.
    frames: Vec<i16>,
    heard: u64,
    /// Silence that waits for room.
    silence: u64,
    paused: bool,
    finished: bool,
    lost: bool,
    /// The last frames are never counted as heard, and stay queued.
    stuck: bool,
}

/// Room for a second.
const ROOM: u64 = 1000 * PER_MS;

impl Device {
    fn queued(&self) -> u64 {
        self.frames.len() as u64 - self.heard + self.silence
    }

    fn pour(&mut self) {
        while self.silence > 0 && (self.frames.len() as u64 - self.heard) < ROOM {
            self.frames.push(0);
            self.silence -= 1;
        }
    }

    /// The loudspeaker plays for this long.
    fn play(&mut self, ms: u64) {
        if !self.paused {
            self.pour();
            let held = if self.stuck && self.finished { 100 * PER_MS } else { 0 };
            self.heard = (self.heard + ms * PER_MS).min((self.frames.len() as u64).saturating_sub(held));
        }
    }
}

struct FakeSpeaker(Rc<RefCell<Device>>);

impl FakeSpeaker {
    fn on(&self) -> Result<core::cell::RefMut<'_, Device>, Lost> {
        let device = self.0.borrow_mut();
        if device.lost {
            return Err(Lost);
        }
        Ok(device)
    }
}

impl Speaker for FakeSpeaker {
    fn write(&mut self, samples: &[i16]) -> Result<usize, Lost> {
        let mut d = self.on()?;
        d.pour();
        if d.silence > 0 {
            return Ok(0);
        }
        let room = ROOM.saturating_sub(d.frames.len() as u64 - d.heard) as usize;
        let n = (samples.len() / 2).min(room);
        d.frames.extend(samples.iter().step_by(2).take(n));
        Ok(n)
    }
    fn silence(&mut self, frames: u64) -> Result<(), Lost> {
        let mut d = self.on()?;
        d.silence += frames;
        d.pour();
        Ok(())
    }
    fn pause(&mut self) -> Result<(), Lost> {
        self.on()?.paused = true;
        Ok(())
    }
    fn resume(&mut self) -> Result<(), Lost> {
        self.on()?.paused = false;
        Ok(())
    }
    fn flush(&mut self) -> Result<(), Lost> {
        let mut d = self.on()?;
        d.frames.clear();
        d.heard = 0;
        d.silence = 0;
        d.finished = false;
        Ok(())
    }
    fn heard(&mut self) -> Result<Heard, Lost> {
        let mut d = self.on()?;
        d.pour();
        Ok(Heard { frames: d.heard, queued: d.queued() })
    }
    fn written(&self) -> u64 {
        let d = self.0.borrow();
        d.frames.len() as u64 + d.silence
    }
    fn finish(&mut self) {
        self.0.borrow_mut().finished = true;
    }
    fn set_volume(&mut self, _: u8) -> Result<(), Lost> {
        Ok(())
    }
    fn underruns(&self) -> u32 {
        0
    }
}

/// Every packet becomes 20 ms of the value of its first byte, plus one so that it is not silence.
struct FakeSound;

impl DecodeSound for FakeSound {
    fn rate(&self) -> u32 {
        48_000
    }
    fn preroll(&self) -> u32 {
        160 * PER_MS as u32
    }
    fn flush(&mut self) {}
    fn decode(&mut self, packet: &[u8], out: &mut Vec<i16>) {
        let value = i16::from(*packet.first().unwrap_or(&0)) + 1;
        out.resize(out.len() + 2 * 20 * PER_MS as usize, value);
    }
}

fn sound() -> (Sound, Rc<RefCell<Device>>) {
    let device = Rc::new(RefCell::new(Device::default()));
    let sound = Sound::new(0, 0, Box::new(FakeSound), Box::new(FakeSpeaker(device.clone()))).unwrap();
    (sound, device)
}

fn packet(ms: i64, value: u8) -> Packet {
    Packet { time: ms * MS, data: alloc::vec![value], ..Packet::default() }
}

/// The accepted sound as runs of (value, milliseconds).
fn runs(device: &Rc<RefCell<Device>>) -> Vec<(i16, u64)> {
    let mut runs: Vec<(i16, u64)> = Vec::new();
    for &f in &device.borrow().frames {
        match runs.last_mut() {
            Some(last) if last.0 == f => last.1 += 1,
            _ => runs.push((f, 1)),
        }
    }
    runs.iter().map(|&(v, n)| (v, n / PER_MS)).collect()
}

fn give(sound: &mut Sound, packets: &[(i64, u8)]) {
    for &(ms, value) in packets {
        sound.push(packet(ms, value));
    }
    sound.feed().unwrap();
}

#[test]
fn what_lies_before_the_origin_is_cut_away() {
    let (mut s, device) = sound();
    s.restart(1_000 * MS).unwrap();
    give(&mut s, &[(960, 1), (990, 2), (1_010, 3)]);
    assert_eq!(runs(&device), [(3, 10), (4, 20)]);
    assert_eq!(s.end(), 1_030 * MS);
}

#[test]
fn silence_stands_where_there_is_no_sound() {
    let (mut s, device) = sound();
    // it starts late, then has a hole; small differences of the times are not holes
    give(&mut s, &[(100, 1), (130, 2), (130, 3), (220, 4)]);
    assert_eq!(runs(&device), [(0, 100), (2, 20), (3, 20), (4, 20), (0, 60), (5, 20)]);
}

#[test]
fn sound_that_is_there_twice_is_cut() {
    let (mut s, device) = sound();
    give(&mut s, &[(0, 1), (20, 2), (40, 3), (0, 9), (60, 4)]);
    assert_eq!(runs(&device), [(2, 20), (3, 20), (4, 20), (5, 20)]);
}

#[test]
fn the_end_of_a_packet_is_trimmed() {
    let (mut s, device) = sound();
    s.push(Packet { trim_end: 15 * MS, ..packet(0, 1) });
    s.feed().unwrap();
    assert_eq!(runs(&device), [(2, 5)]);
}

#[test]
fn only_so_much_waits_and_the_longer_preroll_counts() {
    let (mut s, device) = sound();
    assert_eq!(s.preroll, 160 * MS);
    let many: Vec<(i64, u8)> = (0..40).map(|i| (i * 20, 1)).collect();
    give(&mut s, &many);
    assert_eq!(device.borrow().frames.len() as u64, AHEAD_US as u64 / 1000 * PER_MS);
    assert!(s.satisfied().unwrap() && s.has_packets() && device.borrow().paused);
}

/// A decoder of pictures that shows nothing but has the right times.
#[derive(Default)]
struct Blank {
    waiting: Option<i64>,
    pixels: [u8; 4],
}

impl Decode for Blank {
    fn send(&mut self, _: &[u8], time: i64) -> Result<(), Trouble> {
        self.waiting = Some(time);
        Ok(())
    }
    fn next(&mut self) -> Result<Option<(i64, Picture<'_>)>, Trouble> {
        let Some(time) = self.waiting.take() else {
            return Ok(None);
        };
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
    }
}

struct Show {
    player: Player<&'static [u8], Blank>,
    device: Rc<RefCell<Device>>,
    real: i64,
}

impl Show {
    fn open() -> Show {
        let device = Rc::new(RefCell::new(Device::default()));
        let mut player = Player::open(INDEXED, |_| Some(Blank::default())).ok().unwrap();
        let speaker = FakeSpeaker(device.clone());
        player.add_sound(|_| Some((Box::new(FakeSound), Box::new(speaker))));
        assert!(player.has_sound());
        let mut show = Show { player, device, real: 0 };
        show.run(0);
        show
    }

    fn turn(&mut self) {
        self.player.feed();
        while self.player.wants_step() && !(self.player.is_seeking() && self.player.update(self.real)) {
            self.player.step(self.real);
            self.player.feed();
        }
        self.player.update(self.real);
    }

    /// Run for `ms` of system time while the loudspeaker plays at `speed` percent.
    fn run_at(&mut self, ms: i64, speed: i64) {
        self.turn();
        for _ in 0..ms / 10 {
            self.real += 10 * MS;
            self.device.borrow_mut().play((10 * speed / 100) as u64);
            self.turn();
        }
    }

    fn run(&mut self, ms: i64) {
        self.run_at(ms, 100);
    }

    fn position(&self) -> i64 {
        self.player.position(self.real) / MS
    }
}

#[test]
fn a_paused_film_has_sound_waiting() {
    let show = Show::open();
    let d = show.device.borrow();
    assert!(d.paused && d.heard == 0);
    // enough, and not much more than one packet over it
    assert!((300 * PER_MS..=320 * PER_MS).contains(&(d.frames.len() as u64)), "{}", d.frames.len());
}

#[test]
fn the_pictures_follow_the_sound() {
    let mut show = Show::open();
    show.player.play(show.real);
    // the loudspeaker is half as fast as the system clock
    show.run_at(1_000, 50);
    assert!((450..=560).contains(&show.position()), "{}", show.position());
    let shown = show.player.frame().unwrap().time / MS;
    assert!((show.position() - shown).abs() <= 100, "{shown}");
}

#[test]
fn a_pause_stops_the_sound() {
    let mut show = Show::open();
    show.player.play(show.real);
    show.run(500);
    show.player.pause(show.real);
    let (at, heard) = (show.position(), show.device.borrow().heard);
    show.run(1_000);
    assert_eq!((show.position(), show.device.borrow().heard), (at, heard));
    show.player.play(show.real);
    show.run(200);
    assert!((show.position() - 700).abs() <= 20, "{}", show.position());
}

#[test]
fn after_a_jump_sound_and_picture_start_at_the_target() {
    let mut show = Show::open();
    show.player.play(show.real);
    show.run(200);
    for target in [1_250, 250, 1_000] {
        show.player.seek(target * MS, true, show.real);
        assert!(show.device.borrow().frames.is_empty());
        show.run(0);
        assert_eq!(show.position(), target);
        assert!(!show.device.borrow().paused);
        // what is written first belongs to the target: the sound ends where the queue says it does
        let written = show.device.borrow().frames.len() as i64 / PER_MS as i64;
        assert!((300..=320).contains(&written), "{written}");
        assert_ne!(show.device.borrow().frames[0], 0);
        show.run(300);
        assert!((show.position() - target - 300).abs() <= 30, "{}", show.position());
    }
}

#[test]
fn the_film_ends_when_the_sound_was_played_out() {
    let mut show = Show::open();
    show.player.play(show.real);
    // at half speed the two seconds of sound take four
    show.run_at(3_500, 50);
    assert!(show.player.is_playing() && show.device.borrow().finished);
    show.run_at(1_000, 50);
    assert!(!show.player.is_playing());
    assert_eq!(show.position(), show.player.duration() / MS);
}

#[test]
fn a_speaker_that_never_finishes_does_not_hold_the_end() {
    let mut show = Show::open();
    show.device.borrow_mut().stuck = true;
    show.player.play(show.real);
    show.run(1_900);
    assert!(show.player.is_playing());
    show.run(900);
    assert!(!show.player.is_playing());
    assert_eq!(show.position(), show.player.duration() / MS);
}

#[test]
fn a_lost_loudspeaker_leaves_the_system_clock() {
    let mut show = Show::open();
    show.player.play(show.real);
    show.run(500);
    show.device.borrow_mut().lost = true;
    let before = show.position();
    show.run(10);
    assert!(!show.player.has_sound());
    assert!((show.position() - before - 10).abs() <= 15);
    show.run(500);
    assert!((show.position() - before - 510).abs() <= 15, "{}", show.position());
}
