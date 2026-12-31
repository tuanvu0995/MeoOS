//! Screen recording: pictures of the screen, an area or a window, taken about 30 times a second, encoded as VP8
//! and written to a WebM file as they come. A picture that did not change is not encoded: its time simply goes to
//! the one before. The app shows nothing while it records; the top bar has the "Stop recording" cell, and PrtSc or
//! Super+Shift+5 stop as well. No sound.

use super::{failed, explain, thumb, Choices, Disk, Window};
use alloc::string::String;
use alloc::vec::Vec;
use c3container::webm::{Sink, Writer};
use c3pixel::{scale, Frame};
use capture_core::name::{self, DateTime};
use meokit::capture::{self, Error, Picture, Source};
use meokit::{fs, sandbox, settings, sys, win};
use videoenc::Encoder;

/// The time from one picture to the next, in milliseconds.
const TICK_MS: u32 = 33;
/// Bits per second for each pixel of the picture: 1.4 Mbit at 800 x 600, 6 Mbit at 1920 x 1080.
const BITS_PER_PIXEL: usize = 3;

struct Output(fs::File);

impl Sink for Output {
    fn append(&mut self, data: &[u8]) -> bool {
        self.0.write_all(data).is_ok()
    }
    /// Only at the end, after the last `append`.
    fn patch(&mut self, offset: u64, data: &[u8]) -> bool {
        self.0.seek(fs::Seek::Start(offset)).is_ok() && self.0.write_all(data).is_ok()
    }
}

/// Put `from` into `to`, whose size is that of the recording: in the middle, on black, made smaller if it does
/// not fit and never larger.
fn place(from: &Picture, to: &mut Picture) {
    let (w, h, max_w, max_h) = (from.w as usize, from.h as usize, to.w as usize, to.h as usize);
    if (w, h) == (max_w, max_h) {
        to.px.copy_from_slice(&from.px);
        return;
    }
    let Some(frame) = Frame::new(&from.px, w, h, w) else { return };
    let (mut tw, mut th) = (w, h);
    if tw > max_w {
        (tw, th) = scale::fit_width(w, h, max_w);
    }
    if th > max_h {
        (tw, th) = ((w * max_h / h).clamp(1, max_w), max_h);
    }
    let image = scale::downscale(&frame, tw, th);
    let (tw, th) = (image.width(), image.height());
    to.px.fill(0);
    for row in 0..th {
        let at = (max_h - th) / 2 * max_w + row * max_w + (max_w - tw) / 2;
        to.px[at..at + tw].copy_from_slice(&image.pixels()[row * tw..][..tw]);
    }
}

struct Recording {
    path: String,
    out: Output,
    writer: Writer,
    encoder: Encoder,
    start: u32,
    /// The picture that was encoded last.
    shown: Picture,
}

impl Recording {
    fn start(first: &Picture, choices: &Choices) -> Result<Recording, &'static str> {
        let now = settings::time_text().and_then(|t| DateTime::from_text(&t));
        let now = now.unwrap_or(DateTime { year: 1970, month: 1, day: 1, hour: 0, minute: 0, second: 0 });
        let path = name::prepare_recording(&mut Disk, &sandbox::home_dir(), choices.save, &now).map_err(|_| "No folder to save to")?;
        let (w, h) = (first.w as usize, first.h as usize);
        let kbit = (w * h * BITS_PER_PIXEL / 1000) as u32;
        let encoder = Encoder::open(w, h, kbit).map_err(|_| "Not enough memory to record")?;
        let mut out = Output(fs::File::open(&path, fs::Mode::Write).map_err(|_| "The recording could not be saved")?);
        let writer = Writer::new(&mut out, w as u32, h as u32).map_err(|_| "The recording could not be saved")?;
        let shown = Picture { px: Vec::new(), w: first.w, h: first.h };
        Ok(Recording { path, out, writer, encoder, start: sys::now_ms(), shown })
    }

    fn time(&self) -> u64 {
        u64::from(sys::now_ms().wrapping_sub(self.start))
    }

    /// Encode `picture` if it differs from the last one.
    fn add(&mut self, picture: &Picture) -> Result<(), &'static str> {
        if picture.px == self.shown.px {
            return Ok(());
        }
        let time = self.time();
        let first = self.shown.px.is_empty();
        let packet = self.encoder.encode(&picture.px, time, TICK_MS, first).map_err(|_| "The video could not be encoded")?;
        if let Some(p) = packet {
            self.writer.frame(&mut self.out, p.data, if first { 0 } else { time }, p.key).map_err(|_| "The disk is full")?;
        }
        self.shown.px.clone_from(&picture.px);
        Ok(())
    }
}

/// Record `source` until the user stops it, then show the card of its first picture.
pub fn run(source: Source, choices: &Choices) -> super::Step {
    match record(source, choices) {
        Ok((path, picture)) => thumb::run(&picture, &path),
        Err(what) => {
            failed(what);
            super::Step::Quit
        }
    }
}

/// The file's path and the first picture of it.
fn record(source: Source, choices: &Choices) -> Result<(String, Picture), &'static str> {
    let mut taken = capture::capture(source).map_err(explain)?;
    let mut recording = Recording::start(&taken, choices)?;
    let mut fitted = Picture { px: taken.px.clone(), w: taken.w, h: taken.h };
    // stands for the recording: hidden by the display server, which shows the cell and sends it the click
    let window = Window::open(0, 0, 80, 40, win::NO_CHIP | win::NO_FOCUS | win::FLOATING).ok_or("No window to record with")?;
    if !win::set_recording(window.0, true) {
        return Err("Recording is not possible");
    }
    let mut failure = recording.add(&taken).err();
    let poster = Picture { px: taken.px.clone(), w: taken.w, h: taken.h };
    let mut next = recording.start;
    while failure.is_none() {
        next = next.wrapping_add(TICK_MS);
        // wait for the next picture's time; a click on the cell or a shortcut ends the recording
        let left = (next.wrapping_sub(sys::now_ms()) as i32).clamp(0, TICK_MS as i32);
        if left == 0 {
            next = sys::now_ms();
        }
        match win::wait(window.0, left as u32) {
            Ok(Some(ev)) if matches!(ev.kind, win::EV_CLOSE | win::EV_SESSION) => break,
            Ok(Some(ev)) if ev.kind == win::EV_OPEN => {
                let shot = win::take_open().is_some_and(|a| matches!(a.first().map(String::as_str), Some("screen" | "area")));
                if !shot {
                    break;
                }
            }
            Ok(_) => {}
            Err(()) => break,
        }
        match capture::capture_into(source, &mut taken) {
            Ok(()) => {
                place(&taken, &mut fitted);
                failure = recording.add(&fitted).err();
            }
            // a minimized window, or a screen that never stood still: the last picture stays
            Err(Error::Busy) => {}
            // the window was closed or the screen locked: what there is, is kept
            Err(_) => break,
        }
    }
    win::set_recording(window.0, false);
    let duration = recording.time();
    let Recording { path, mut out, writer, .. } = recording;
    if writer.finish(&mut out, duration).is_err() {
        failure = failure.or(Some("The disk is full"));
    }
    if let Some(what) = failure {
        failed(what); // the file holds what was written before
    }
    Ok((path, poster))
}
