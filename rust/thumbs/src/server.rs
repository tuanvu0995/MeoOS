//! The helper's side: one request after the other until the input ends.
//!
//! A helper program calls `serve` (pictures and their details) or `serve_media` (songs, videos) with its standard input and
//! output, after it has given up every right it does not need for that. A decoder that stops the process
//! takes one request with it; the client marks that file and starts a new helper.

use crate::protocol::{Data, Details, Failure, Kind, Media, Read, Reply, Request};
use crate::protocol::{DATA_LEN, DETAIL_MAX, FILE_MAX, ORIGINAL_MAX, READ_MAX, REQUEST_LEN, SIDE_MAX, TEXT_MAX};
use alloc::boxed::Box;
use alloc::format;
use alloc::string::String;
use alloc::vec::Vec;
use c3pixel::exif::{self, Exif, Shot};
use c3pixel::picture::{Error, Limits};
use c3pixel::png_dec::{Packed, Unzip};
use c3pixel::{file, resample, Picture};

/// The two pipes.
pub trait Pipes {
    /// Read up to `buf.len()` bytes; 0 at the end of the input.
    fn read(&mut self, buf: &mut [u8]) -> usize;
    /// Write everything; false when nobody listens any more.
    fn write(&mut self, data: &[u8]) -> bool;
}

/// Makes the decompressor for one PNG file.
pub type NewUnzip = for<'a> fn(Packed<'a>) -> Box<dyn Unzip + 'a>;

/// What a helper says about one file.
#[derive(Default)]
pub struct Answer {
    pub failure: Option<Failure>,
    /// Sent only without a failure.
    pub picture: Option<Picture>,
    /// The size of the picture or of the video's frames, upright; (0, 0) when not known.
    pub original: (u32, u32),
    /// Media only. Texts longer than `TEXT_MAX` are cut.
    pub media: Media,
}

/// The file of a media request, read through the client.
pub struct File<'a, P: Pipes> {
    pipes: &'a mut P,
    id: u32,
    len: u64,
    /// The client broke the protocol or left; nothing more is asked.
    lost: bool,
}

/// A range that could not be read: the file failed, the request's total is used up, or the client is gone.
#[derive(Clone, Copy, Debug, PartialEq, Eq)]
pub struct ReadError;

impl<P: Pipes> File<'_, P> {
    /// The size of the file.
    pub fn len(&self) -> u64 {
        self.len
    }

    pub fn is_empty(&self) -> bool {
        self.len == 0
    }

    /// Fill `buf` from position `pos`. Returns how much was filled: less than the buffer only at the end.
    pub fn read_at(&mut self, pos: u64, buf: &mut [u8]) -> Result<usize, ReadError> {
        let mut done = 0;
        while done < buf.len() && !self.lost {
            let at = pos.saturating_add(done as u64);
            let want = (buf.len() - done).min(READ_MAX);
            if at >= self.len {
                break;
            }
            let n = self.ask(at, &mut buf[done..done + want])?;
            done += n;
            if n < want {
                break;
            }
        }
        if self.lost {
            Err(ReadError)
        } else {
            Ok(done)
        }
    }

    fn ask(&mut self, pos: u64, buf: &mut [u8]) -> Result<usize, ReadError> {
        let question = Read { id: self.id, pos, len: buf.len() as u32 };
        let mut head = [0; DATA_LEN];
        let answered = self.pipes.write(&question.encode()) && fill(self.pipes, &mut head);
        let data = Data::decode(&head).filter(|d| answered && d.id == self.id && d.len as usize <= buf.len());
        let Some(data) = data else {
            self.lost = true;
            return Err(ReadError);
        };
        if !fill(self.pipes, &mut buf[..data.len as usize]) {
            self.lost = true;
            return Err(ReadError);
        }
        if data.ok {
            Ok(data.len as usize)
        } else {
            Err(ReadError)
        }
    }
}

/// Serve picture requests, previews and details, until the input ends, a request is nonsense, or nobody reads
/// the replies.
pub fn serve(pipes: &mut impl Pipes, unzip: NewUnzip) {
    let mut data = Vec::new();
    while let Some(q) = request(pipes) {
        if q.kind == Kind::Media {
            return;
        }
        if q.len > FILE_MAX as u64 || data.try_reserve_exact((q.len as usize).saturating_sub(data.len())).is_err() {
            return;
        }
        data.resize(q.len as usize, 0);
        if !fill(pipes, &mut data) {
            return;
        }
        let answer = if q.kind == Kind::Details {
            details(&data).map(|d| {
                // The texts travel as the title of the reply.
                let media = Media { title: d.join(), ..Media::default() };
                Answer { original: (d.width, d.height), media, ..Answer::default() }
            })
        } else {
            preview(&data, q.max_side.clamp(1, SIDE_MAX), unzip).map(|(p, original)| Answer {
                picture: Some(p),
                original,
                ..Answer::default()
            })
        };
        let answer = answer.unwrap_or_else(|e| Answer { failure: Some(failure(e)), ..Answer::default() });
        if !reply(pipes, q.id, &answer, q.kind == Kind::Details) {
            return;
        }
    }
}

/// Serve media requests. `handle` gets the file and the longest side of the picture wanted (0 for none). A
/// request for details is answered with `Unsupported`.
pub fn serve_media<P: Pipes>(pipes: &mut P, mut handle: impl FnMut(&mut File<'_, P>, u16) -> Answer) {
    while let Some(q) = request(pipes) {
        match q.kind {
            Kind::Media => {
                let mut file = File { pipes: &mut *pipes, id: q.id, len: q.len, lost: false };
                let answer = handle(&mut file, q.max_side.min(SIDE_MAX));
                if file.lost || !reply(pipes, q.id, &answer, true) {
                    return;
                }
            }
            Kind::Details => {
                let answer = Answer { failure: Some(Failure::Unsupported), ..Answer::default() };
                if !skip(pipes, q.len) || !reply(pipes, q.id, &answer, true) {
                    return;
                }
            }
            Kind::Picture => return,
        }
    }
}

/// Read and drop the file that follows a request.
fn skip(pipes: &mut impl Pipes, len: u64) -> bool {
    if len > FILE_MAX as u64 {
        return false;
    }
    let mut left = len as usize;
    let mut block = [0; 4096];
    while left > 0 {
        let n = left.min(block.len());
        if !fill(pipes, &mut block[..n]) {
            return false;
        }
        left -= n;
    }
    true
}

/// What a picture file says about itself. Nothing is decoded.
pub fn details(data: &[u8]) -> Result<Details, Error> {
    let info = file::info(data)?;
    let (w, h) = info.upright_size();
    let known = |v: usize| u32::try_from(v).ok().filter(|&v| v <= ORIGINAL_MAX);
    let (width, height) = known(w).zip(known(h)).unwrap_or_default();
    // The orientation of a PNG file is not applied when it is shown, so `info` is right about its size.
    let block = exif::block_of(data).unwrap_or_default();
    let (e, s) = (Exif::parse(block), Shot::parse(block));
    let text = |t: &[u8]| String::from(String::from_utf8_lossy(t).trim());
    Ok(Details {
        width,
        height,
        taken: taken(&text(&e.taken)),
        camera: camera(&text(&e.make), &text(&e.model)),
        lens: text(&s.lens),
        exposure: text(&s.exposure),
        aperture: text(&s.aperture),
        iso: text(&s.iso),
        focal: text(&s.focal),
        position: text(&s.position),
    })
}

/// "YYYY:MM:DD HH:MM:SS" as it is shown, "24 Dec 2026 10:00". Empty for anything else, such as the blanks or
/// zeros that cameras write when they do not know the time.
fn taken(stored: &str) -> String {
    const MONTHS: [&str; 12] = ["Jan", "Feb", "Mar", "Apr", "May", "Jun", "Jul", "Aug", "Sep", "Oct", "Nov", "Dec"];
    let parts = || {
        let number = |at: usize, len: usize| {
            let digits = stored.get(at..at + len).filter(|d| d.bytes().all(|c| c.is_ascii_digit()))?;
            digits.parse::<usize>().ok()
        };
        let (year, month, day) = (number(0, 4)?, number(5, 2)?, number(8, 2)?);
        let (hour, minute) = (number(11, 2)?, number(14, 2)?);
        let month = MONTHS.get(month.checked_sub(1)?)?;
        let known = year > 0 && (1..=31).contains(&day) && hour < 24 && minute < 60;
        known.then(|| format!("{day} {month} {year} {hour:02}:{minute:02}"))
    };
    parts().unwrap_or_default()
}

/// Maker and model as one name. Many models begin with their maker's name, which is then not repeated.
fn camera(make: &str, model: &str) -> String {
    let brand = make.split(' ').next().unwrap_or_default();
    let named = model.get(..brand.len()).is_some_and(|start| start.eq_ignore_ascii_case(brand));
    let mut name = String::new();
    if !named || model.is_empty() {
        name.push_str(make);
    }
    if !name.is_empty() && !model.is_empty() {
        name.push(' ');
    }
    name.push_str(model);
    name.truncate(DETAIL_MAX); // ASCII: every byte is a character
    name
}

/// The status for an error of the picture decoders.
pub fn failure(e: Error) -> Failure {
    match e {
        Error::Invalid => Failure::Invalid,
        Error::Unsupported => Failure::Unsupported,
        Error::TooLarge => Failure::TooLarge,
    }
}

fn request(pipes: &mut impl Pipes) -> Option<Request> {
    let mut head = [0; REQUEST_LEN];
    if !fill(pipes, &mut head) {
        return None;
    }
    Request::decode(&head)
}

fn fill(pipes: &mut impl Pipes, mut buf: &mut [u8]) -> bool {
    while !buf.is_empty() {
        match pipes.read(buf) {
            0 => return false,
            n => buf = buf.get_mut(n..).unwrap_or_default(),
        }
    }
    true
}

/// `with_texts` is false for a preview of a picture, which has none.
fn reply(pipes: &mut impl Pipes, id: u32, a: &Answer, with_texts: bool) -> bool {
    let picture = a.picture.as_ref().filter(|p| a.failure.is_none() && p.width().max(p.height()) <= SIDE_MAX.into());
    let none = Media::default();
    let m = if with_texts { &a.media } else { &none };
    let texts = [&m.title, &m.artist, &m.album].map(|t| {
        let mut end = t.len().min(TEXT_MAX);
        while !t.is_char_boundary(end) {
            end -= 1;
        }
        &t[..end]
    });
    let head = Reply {
        id,
        status: a.failure.map_or(0, |f| f as u8),
        alpha: picture.is_some_and(|p| p.alpha),
        original: a.original,
        size: picture.map_or((0, 0), |p| (p.width() as u16, p.height() as u16)),
        duration: m.duration.and_then(|d| i64::try_from(d).ok()).unwrap_or(-1),
        cover: m.cover,
        texts: texts.map(|t| t.len() as u16),
    };
    if !pipes.write(&head.encode()) || !texts.iter().all(|t| pipes.write(t.as_bytes())) {
        return false;
    }
    let pixels = picture.map_or(&[][..], |p| p.image.pixels());
    let mut block = [0u8; 4096];
    pixels.chunks(block.len() / 4).all(|part| {
        part.iter().zip(block.chunks_exact_mut(4)).for_each(|(v, b)| b.copy_from_slice(&v.to_le_bytes()));
        pipes.write(&block[..part.len() * 4])
    })
}

/// The preview of a picture file: upright, at most `max` on its longer side, never enlarged. Also the size of
/// the picture itself. Media helpers use it for an embedded cover.
pub fn preview(data: &[u8], max: u16, unzip: NewUnzip) -> Result<(Picture, (u32, u32)), Error> {
    let limits = Limits::default();
    let info = file::info(data)?;
    let (w, h) = info.upright_size();
    limits.check(w, h)?;
    let (tw, th) = fit((w, h), usize::from(max.max(1)));
    let p = match file::thumbnail(data, &info, (tw, th)) {
        Some(p) => p,
        None => file::decode(data, &limits, Some((tw, th)), unzip)?,
    };
    let p = if (p.width(), p.height()) == (tw, th) { p } else { resample::resize(&p, tw as u32, th as u32)? };
    Ok((p, (w as u32, h as u32)))
}

/// `size` shrunk so that neither side is above `max`, keeping its shape.
fn fit(size: (usize, usize), max: usize) -> (usize, usize) {
    let long = size.0.max(size.1);
    if long <= max {
        return size;
    }
    let side = |v: usize| ((v * max + long / 2) / long).max(1);
    (side(size.0), side(size.1))
}
