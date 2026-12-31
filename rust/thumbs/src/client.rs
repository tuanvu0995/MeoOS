//! The program's side. Nothing here blocks: the program moves the bytes between this and the helper's pipes
//! from its event loop. One `Client` talks to one helper; a program that shows pictures and songs has one for
//! each.
//!
//! 1. `want` names the previews that are on screen now, most important first. Call it again after scrolling;
//!    what is no longer named is not asked for.
//! 2. `next_load` says which file is next. For a picture, or its details, read it and call `load`; for a media file call `open`
//!    with its size. Call `unreadable` if that fails.
//! 3. Write `output` to the helper when its pipe takes data and report with `wrote`.
//! 4. Give what the helper sends to `received`.
//! 5. Media only: while `next_read` names a range of the file, read it and call `read` (or `read_failed`).
//! 6. Call `tick` regularly, after moving bytes. When it, or `received`, returns true: kill the helper and start a new one.
//! 7. `get` gives the state of a preview, `media` and `details` what the file says about itself.
//!
//! One request is under way at a time. **The helper is not trusted**: every message is checked against the
//! request before it is used, and it gets no more of the file than `READ_TOTAL_MAX`.

use crate::cache::{Cache, Entry};
use crate::protocol::{self, Data, Details, Failure, Kind, Media, Read, Reply, Request};
use crate::protocol::{FILE_MAX, ORIGINAL_MAX, READ_LEN, READ_MAX, READ_TOTAL_MAX, REPLY_LEN, SIDE_MAX, TEXT_MAX};
use alloc::string::String;
use alloc::vec::Vec;
use c3pixel::{Image, Picture};

/// Longest time a picture request may stand still, with no byte moved either way, in milliseconds.
pub const TIME_LIMIT_MS: u64 = 5_000;
/// The same for a media file: it includes the program's reading and the helper's decoding.
pub const MEDIA_TIME_LIMIT_MS: u64 = 20_000;
/// Longest time for a whole request, however steadily it moves. Without `poll`, a large file moves through a
/// pipe one bufferful per timer tick.
pub const TOTAL_LIMIT_MS: u64 = 60_000;
/// A usual size for the cache: 64 previews of 256 x 256, or thousands of small ones.
pub const CACHE_BYTES: usize = 16 << 20;
/// Most reads for one request.
const READS_MAX: u32 = 1 << 16;

/// What a preview is of. A file that changed has another size or time, so it is a new preview. The path is a
/// name only; a cover shared by many songs can be named after its bytes.
#[derive(Clone, Debug, Default, PartialEq, Eq, PartialOrd, Ord)]
pub struct Key {
    pub path: String,
    pub size: u64,
    /// Modification time, or 0 while the file system has none.
    pub stamp: u64,
    /// Longest side of the preview, up to `SIDE_MAX`. 0, for media only: the texts without a picture.
    pub max_side: u16,
    pub kind: Kind,
}

#[derive(Debug, PartialEq)]
pub enum State<'a> {
    /// Show the plain icon meanwhile.
    Waiting,
    Ready {
        picture: &'a Picture,
        original: (u32, u32),
    },
    /// A media file that was read and has no picture, or none was asked for. Also details that arrived.
    NoPicture,
    Failed(Failure),
}

struct Flight {
    key: Key,
    id: u32,
    /// Set by `load` or `open`.
    deadline: Option<u64>,
    /// The end that `deadline` cannot move past.
    last: u64,
    /// Bytes have moved since the last `tick`.
    moved: bool,
    /// Bytes for the helper, with how many of them have been written.
    out: Vec<u8>,
    sent: usize,
    /// Bytes from the helper that do not make a whole message yet.
    input: Vec<u8>,
    /// Size of a media file.
    file_len: u64,
    /// The range the helper is waiting for.
    asked: Option<(u64, usize)>,
    reads: u32,
    total: u64,
}

impl Flight {
    fn idle_limit(&self) -> u64 {
        match self.key.kind {
            Kind::Picture | Kind::Details => TIME_LIMIT_MS,
            Kind::Media => MEDIA_TIME_LIMIT_MS,
        }
    }

    fn begin(&mut self, now: u64) {
        self.last = now.saturating_add(TOTAL_LIMIT_MS);
        self.deadline = Some(now.saturating_add(self.idle_limit()));
    }

    fn all_sent(&self) -> bool {
        self.sent == self.out.len()
    }

    /// Append the answer to a read.
    fn answer(&mut self, ok: bool, bytes: &[u8]) {
        if self.all_sent() {
            self.out.clear();
            self.sent = 0;
        }
        let head = Data { id: self.id, ok, len: bytes.len() as u32 }.encode();
        if self.out.try_reserve(head.len() + bytes.len()).is_ok() {
            self.out.extend_from_slice(&head);
            self.out.extend_from_slice(bytes);
        }
    }
}

pub struct Client {
    cache: Cache,
    flight: Option<Flight>,
    next_id: u32,
    finished: u64,
}

impl Client {
    /// `cache_bytes` is the most memory for the pixels of finished previews, such as `CACHE_BYTES`.
    pub fn new(cache_bytes: usize) -> Client {
        Client { cache: Cache::new(cache_bytes), flight: None, next_id: 0, finished: 0 }
    }

    /// Forget all finished previews.
    pub fn clear(&mut self) {
        self.cache.clear();
    }

    /// The previews that matter now, visible ones first. A request that is already under way is finished.
    /// When they do not all fit in the cache, those at the end of the list are left waiting.
    pub fn want(&mut self, keys: impl IntoIterator<Item = Key>) {
        self.cache.want(keys.into_iter().collect());
    }

    pub fn get(&self, key: &Key) -> State<'_> {
        let Some(e) = self.cache.get(key) else {
            return State::Waiting;
        };
        match (e.failure, &e.picture) {
            (Some(f), _) => State::Failed(f),
            (None, Some(picture)) => State::Ready { picture, original: e.original },
            (None, None) => State::NoPicture,
        }
    }

    /// The size of the picture or of the video's frames, upright, when known: also after a failure, such as
    /// a video without a decoder.
    pub fn original(&self, key: &Key) -> Option<(u32, u32)> {
        self.cache.get(key).map(|e| e.original).filter(|o| o.0 > 0 && o.1 > 0)
    }

    /// Texts, length and cover number of a media file that was read, also when it gave no picture.
    pub fn media(&self, key: &Key) -> Option<&Media> {
        self.cache.get(key).filter(|_| key.kind == Kind::Media).map(|e| &e.media)
    }

    /// What a picture file says about itself, for a key of `Kind::Details` whose `get` is `NoPicture`.
    pub fn details(&self, key: &Key) -> Option<&Details> {
        self.cache.get(key)?.details.as_ref()
    }

    /// The file to start now, if any. The same answer until `load`, `open` or `unreadable`.
    pub fn next_load(&mut self) -> Option<&Key> {
        if self.flight.as_ref().is_some_and(|f| f.deadline.is_none() && !self.cache.is_wanted(&f.key)) {
            self.flight = None;
        }
        if self.flight.is_none() {
            let key = self.cache.first_missing()?.clone();
            self.next_id = self.next_id.wrapping_add(1);
            self.flight = Some(Flight {
                key,
                id: self.next_id,
                deadline: None,
                last: 0,
                moved: false,
                out: Vec::new(),
                sent: 0,
                input: Vec::new(),
                file_len: 0,
                asked: None,
                reads: 0,
                total: 0,
            });
        }
        self.flight.as_ref().filter(|f| f.deadline.is_none()).map(|f| &f.key)
    }

    /// The bytes of the picture file that `next_load` named, or of a picture inside it.
    pub fn load(&mut self, data: &[u8], now: u64) {
        let Some(f) = self.flight.as_mut().filter(|f| f.deadline.is_none() && f.key.kind != Kind::Media) else {
            return;
        };
        let (kind, side) = (f.key.kind, f.key.max_side);
        if data.len() > FILE_MAX || (kind == Kind::Picture && !(1..=SIDE_MAX).contains(&side)) {
            return self.fail(Failure::TooLarge);
        }
        let head = Request { id: f.id, kind, max_side: side, len: data.len() as u64 }.encode();
        if f.out.try_reserve_exact(head.len() + data.len()).is_err() {
            return self.fail(Failure::OutOfMemory);
        }
        f.out.extend_from_slice(&head);
        f.out.extend_from_slice(data);
        f.begin(now);
    }

    /// Start on the media file that `next_load` named; `file_len` is its size now.
    pub fn open(&mut self, file_len: u64, now: u64) {
        let Some(f) = self.flight.as_mut().filter(|f| f.deadline.is_none() && f.key.kind == Kind::Media) else {
            return;
        };
        let side = f.key.max_side;
        if side > SIDE_MAX {
            return self.fail(Failure::TooLarge);
        }
        f.out.extend_from_slice(&Request { id: f.id, kind: Kind::Media, max_side: side, len: file_len }.encode());
        f.file_len = file_len;
        f.begin(now);
    }

    /// The file that `next_load` named cannot be opened or read, or changed while it was read.
    pub fn unreadable(&mut self) {
        if self.flight.as_ref().is_some_and(|f| f.deadline.is_none()) {
            self.fail(Failure::Unreadable);
        }
    }

    /// The range of the open media file that the helper waits for: position and length, inside the file.
    pub fn next_read(&self) -> Option<(u64, usize)> {
        self.flight.as_ref().and_then(|f| f.asked)
    }

    /// The bytes of the range that `next_read` named. Fewer are passed on as they are.
    pub fn read(&mut self, bytes: &[u8]) {
        let Some(f) = &mut self.flight else { return };
        let Some((_, len)) = f.asked.take() else {
            return;
        };
        f.answer(true, bytes.get(..len).unwrap_or(bytes));
    }

    /// The range cannot be read. The helper decides what it can still say about the file.
    pub fn read_failed(&mut self) {
        let Some(f) = &mut self.flight else { return };
        if f.asked.take().is_some() {
            f.answer(false, &[]);
        }
    }

    /// Bytes waiting to be written to the helper.
    pub fn output(&self) -> &[u8] {
        self.flight.as_ref().map_or(&[], |f| &f.out[f.sent..])
    }

    /// `n` bytes of `output` were written.
    pub fn wrote(&mut self, n: usize) {
        if let Some(f) = &mut self.flight {
            f.sent = f.sent.saturating_add(n).min(f.out.len());
            f.moved |= n > 0;
        }
    }

    /// Bytes from the helper. True when the helper must be restarted.
    pub fn received(&mut self, data: &[u8]) -> bool {
        if let Some(f) = &mut self.flight {
            f.moved |= !data.is_empty();
        }
        if data.is_empty() || self.take(data).is_ok() {
            return false;
        }
        self.failed();
        true
    }

    /// The helper ended by itself, or a pipe broke.
    pub fn failed(&mut self) {
        if self.flight.as_ref().is_some_and(|f| f.deadline.is_some()) {
            self.fail(Failure::Helper);
        }
    }

    /// True when the request under way is over its time and the helper must be restarted.
    pub fn tick(&mut self, now: u64) -> bool {
        if let Some(f) = &mut self.flight {
            if f.moved && f.deadline.is_some() {
                f.moved = false;
                f.deadline = Some(now.saturating_add(f.idle_limit()).min(f.last));
            }
        }
        let late = self.flight.as_ref().and_then(|f| f.deadline).is_some_and(|d| now >= d);
        if late {
            self.failed();
        }
        late
    }

    /// True while a request is under way or one can be started.
    pub fn busy(&self) -> bool {
        self.flight.as_ref().is_some_and(|f| f.deadline.is_some()) || self.cache.first_missing().is_some()
    }

    /// How many requests have ended, well or not.
    pub fn finished(&self) -> u64 {
        self.finished
    }

    fn fail(&mut self, failure: Failure) {
        self.finish(Entry::failed(failure));
    }

    fn finish(&mut self, entry: Entry) {
        if let Some(f) = self.flight.take() {
            self.finished += 1;
            self.cache.put(f.key, entry);
        }
    }

    /// Err for anything that does not fit the request.
    fn take(&mut self, data: &[u8]) -> Result<(), ()> {
        // The helper speaks only when it has all we had for it.
        let f = self.flight.as_mut().filter(|f| !f.out.is_empty() && f.all_sent() && f.asked.is_none()).ok_or(())?;
        let max = usize::from(f.key.max_side);
        if f.input.len() + data.len() > REPLY_LEN + 3 * TEXT_MAX + max * max * 4 {
            return Err(());
        }
        f.input.try_reserve(data.len()).map_err(|_| ())?;
        f.input.extend_from_slice(data);
        match f.input.get(..2) {
            Some(b"TG") => take_read(f),
            Some(b"TR") => {
                if let Some(entry) = take_reply(f)? {
                    self.finish(entry);
                }
                Ok(())
            }
            None if f.input.first() == Some(&b'T') => Ok(()),
            _ => Err(()),
        }
    }
}

fn take_read(f: &mut Flight) -> Result<(), ()> {
    let Some(head) = f.input.first_chunk::<READ_LEN>() else {
        return Ok(());
    };
    let q = Read::decode(head).filter(|q| q.id == f.id && f.key.kind == Kind::Media).ok_or(())?;
    f.reads += 1;
    // Nothing may follow a question, and a helper that only asks does not go on for ever.
    if f.input.len() != READ_LEN || q.len as usize > READ_MAX || f.reads > READS_MAX {
        return Err(());
    }
    f.input.clear();
    let len = u64::from(q.len).min(f.file_len.saturating_sub(q.pos));
    f.total = f.total.saturating_add(len);
    if f.total > READ_TOTAL_MAX {
        f.answer(false, &[]);
    } else if len == 0 {
        f.answer(true, &[]);
    } else {
        f.asked = Some((q.pos, len as usize));
    }
    Ok(())
}

/// None while the reply is not complete.
fn take_reply(f: &mut Flight) -> Result<Option<Entry>, ()> {
    let Some(head) = f.input.first_chunk::<REPLY_LEN>() else {
        return Ok(None);
    };
    let r = Reply::decode(head).filter(|r| r.id == f.id).ok_or(())?;
    let failure = match r.status {
        0 => None,
        s => Some(Failure::from_status(s).ok_or(())?),
    };
    let media = f.key.kind == Kind::Media;
    let details = f.key.kind == Kind::Details;
    let (w, h) = (usize::from(r.size.0), usize::from(r.size.1));
    let max = usize::from(f.key.max_side);
    let pixels = (w, h) != (0, 0);
    let known = |v: u32| v <= ORIGINAL_MAX;
    let texts = r.texts.map(usize::from);
    let fits = !pixels || (failure.is_none() && (1..=max).contains(&w) && (1..=max).contains(&h));
    // A picture request that succeeds has pixels and a size; only media has texts, and details their one.
    let complete = media || details || failure.is_some() || (pixels && r.original.0 > 0 && r.original.1 > 0);
    let no_texts = texts == [0; 3] || (details && failure.is_none() && texts[1..] == [0; 2]);
    let plain = media || (no_texts && r.cover == 0 && r.duration == -1 && !(details && pixels));
    if !fits
        || !complete
        || !plain
        || !known(r.original.0)
        || !known(r.original.1)
        || texts.iter().any(|t| *t > TEXT_MAX)
    {
        return Err(());
    }
    let start = REPLY_LEN + texts.iter().sum::<usize>();
    let want = start + w * h * 4;
    if f.input.len() != want {
        return if f.input.len() < want { Ok(None) } else { Err(()) };
    }
    let mut at = REPLY_LEN;
    let mut text = |len: usize| {
        at += len;
        core::str::from_utf8(&f.input[at - len..at]).map(String::from).map_err(|_| ())
    };
    let media = protocol::Media {
        duration: u64::try_from(r.duration).ok(),
        cover: r.cover,
        title: text(texts[0])?,
        artist: text(texts[1])?,
        album: text(texts[2])?,
    };
    let picture = if pixels {
        let mut px = Vec::new();
        px.try_reserve_exact(w * h).map_err(|_| ())?;
        px.extend(f.input[start..].chunks_exact(4).map(|c| u32::from_le_bytes([c[0], c[1], c[2], c[3]])));
        Some(Picture { image: Image::from_vec(px, w, h).ok_or(())?, alpha: r.alpha })
    } else {
        None
    };
    let (media, details) = if details && failure.is_none() {
        (protocol::Media::default(), Some(Details::split(r.original, &media.title).ok_or(())?))
    } else {
        (media, None)
    };
    Ok(Some(Entry { picture, original: r.original, media, details, failure }))
}
