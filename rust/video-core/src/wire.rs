//! The bytes on the two pipes between the front part of the app and its player (docs/apps/video.md, "Reading strangers'
//! files"). The player reads files from anywhere and may have been taken over, so the front trusts nothing it says:
//! every message has one of a few kinds with a fixed, small length, and carries numbers only. Never a path, a name or
//! a text that the front would show or open.
//!
//! A message is one byte of kind, four bytes of length (little endian) and that many bytes.

use crate::codec::CodecId;
use alloc::string::String;
use alloc::vec::Vec;
use c3container::subtitle::MAX_FILE;

const HEADER: usize = 5;
/// The longest message of the player.
const FROM_PLAYER_MAX: usize = 14;
/// The longest name of a subtitle file, in bytes.
pub const NAME_MAX: usize = 255;
/// The longest message of the front: a subtitle file with its name.
const FROM_FRONT_MAX: usize = 2 + NAME_MAX + MAX_FILE as usize;

/// Why the player could not play.
#[derive(Clone, Copy, Debug, PartialEq, Eq)]
pub enum Failure {
    /// Not a video, not a format that is read, or damaged.
    Unsupported = 1,
    NoH264 = 2,
    NoH265 = 3,
    /// The player could not give up its rights, and so it read nothing.
    NotRestricted = 4,
}

/// How the player draws, for measurements (`video --bench`, docs/graphics/frame-timing.md).
#[derive(Clone, Copy, Debug, Default, PartialEq, Eq)]
pub enum Pacing {
    /// Two window buffers, the next picture as soon as one is free: what a film plays with.
    #[default]
    Frames,
    /// One window buffer, by the clock alone.
    Clock,
    /// Two window buffers, the next picture only when the last one is on the screen.
    Shown,
}

impl Pacing {
    /// Its name, as an argument of the command and of the player.
    pub fn name(self) -> &'static str {
        match self {
            Pacing::Frames => "frames",
            Pacing::Clock => "clock",
            Pacing::Shown => "shown",
        }
    }

    pub fn parse(name: &str) -> Option<Pacing> {
        [Pacing::Frames, Pacing::Clock, Pacing::Shown].into_iter().find(|p| p.name() == name)
    }
}

/// What the player tells the front.
#[derive(Clone, Copy, Debug, PartialEq, Eq)]
pub enum FromPlayer {
    /// The file was opened and its first picture is there.
    Ready,
    Failed(Failure),
    /// The user wants to open another film.
    OpenFilm,
    /// The user wants to add a subtitle file.
    OpenSubtitles,
    /// The subtitle file that was sent had subtitles, or had none.
    Subtitles(bool),
    /// The volume to store: level 0 to 100 and whether it is muted.
    Volume {
        level: u8,
        muted: bool,
    },
    /// The figures of `--stats`, sent before the player ends.
    Stats {
        shown: u32,
        dropped: u32,
        sound: bool,
        underruns: u32,
        /// The window covered the screen at some time.
        full: bool,
    },
    /// Whether a film plays in the window of this number, which is not minimised: the screen must not lock by itself.
    Playing {
        window: i32,
        on: bool,
    },
    /// Where the film is and how long it is, in milliseconds: sent when it pauses or ends, about every 10 seconds
    /// while it plays, and at the last.
    Position {
        at_ms: u32,
        total_ms: u32,
    },
    /// The film needs decoders of the codec add-on that the player was not given: for its pictures (none, H.264 or
    /// H.265) and, with `sound`, for AAC. The player ends; the front part starts them and another player.
    Needs {
        picture: Option<CodecId>,
        sound: bool,
    },
}

/// What the front tells the player.
#[derive(Clone, Debug, PartialEq, Eq)]
pub enum FromFront {
    /// A subtitle file, as its bytes, with the name the menu shows.
    Subtitles { name: String, content: Vec<u8> },
    /// The user did not open anything after all.
    Cancel,
    /// Another player has taken over: end.
    Quit,
}

/// The other side sent something that is not a message.
#[derive(Clone, Copy, Debug, PartialEq, Eq)]
pub struct Wrong;

fn frame(kind: u8, payload: &[u8]) -> Vec<u8> {
    let mut out = Vec::with_capacity(HEADER + payload.len());
    out.push(kind);
    out.extend_from_slice(&(payload.len() as u32).to_le_bytes());
    out.extend_from_slice(payload);
    out
}

impl FromPlayer {
    pub fn encode(self) -> Vec<u8> {
        match self {
            FromPlayer::Ready => frame(1, &[]),
            FromPlayer::Failed(f) => frame(2, &[f as u8]),
            FromPlayer::OpenFilm => frame(3, &[]),
            FromPlayer::OpenSubtitles => frame(4, &[]),
            FromPlayer::Subtitles(taken) => frame(5, &[u8::from(taken)]),
            FromPlayer::Volume { level, muted } => frame(6, &[level, u8::from(muted)]),
            FromPlayer::Stats { shown, dropped, sound, underruns, full } => {
                let mut p = [0; FROM_PLAYER_MAX];
                p[..4].copy_from_slice(&shown.to_le_bytes());
                p[4..8].copy_from_slice(&dropped.to_le_bytes());
                p[8] = u8::from(sound);
                p[9..13].copy_from_slice(&underruns.to_le_bytes());
                p[13] = u8::from(full);
                frame(7, &p)
            }
            FromPlayer::Playing { window, on } => {
                let mut p = [0; 5];
                p[..4].copy_from_slice(&window.to_le_bytes());
                p[4] = u8::from(on);
                frame(8, &p)
            }
            FromPlayer::Position { at_ms, total_ms } => {
                let mut p = [0; 8];
                p[..4].copy_from_slice(&at_ms.to_le_bytes());
                p[4..].copy_from_slice(&total_ms.to_le_bytes());
                frame(9, &p)
            }
            FromPlayer::Needs { picture, sound } => frame(10, &[picture.map_or(0, |c| c as u8), u8::from(sound)]),
        }
    }

    fn decode(kind: u8, p: &[u8]) -> Result<FromPlayer, Wrong> {
        let flag = |b: u8| match b {
            0 => Ok(false),
            1 => Ok(true),
            _ => Err(Wrong),
        };
        let word = |b: &[u8]| b.try_into().map(u32::from_le_bytes).map_err(|_| Wrong);
        Ok(match (kind, p) {
            (1, []) => FromPlayer::Ready,
            (2, &[f]) => FromPlayer::Failed(match f {
                1 => Failure::Unsupported,
                2 => Failure::NoH264,
                3 => Failure::NoH265,
                4 => Failure::NotRestricted,
                _ => return Err(Wrong),
            }),
            (3, []) => FromPlayer::OpenFilm,
            (4, []) => FromPlayer::OpenSubtitles,
            (5, &[taken]) => FromPlayer::Subtitles(flag(taken)?),
            (6, &[level @ 0..=100, muted]) => FromPlayer::Volume { level, muted: flag(muted)? },
            (7, p) if p.len() == FROM_PLAYER_MAX => FromPlayer::Stats {
                shown: word(&p[..4])?,
                dropped: word(&p[4..8])?,
                sound: flag(p[8])?,
                underruns: word(&p[9..13])?,
                full: flag(p[13])?,
            },
            (8, &[a, b, c, d, on]) => FromPlayer::Playing { window: i32::from_le_bytes([a, b, c, d]), on: flag(on)? },
            (9, p) if p.len() == 8 => FromPlayer::Position { at_ms: word(&p[..4])?, total_ms: word(&p[4..])? },
            (10, &[picture, sound]) => FromPlayer::Needs {
                picture: match picture {
                    0 => None,
                    1 => Some(CodecId::H264),
                    2 => Some(CodecId::H265),
                    _ => return Err(Wrong),
                },
                sound: flag(sound)?,
            },
            _ => return Err(Wrong),
        })
    }
}

impl FromFront {
    /// `None` for a name or a file that is too long.
    pub fn encode(&self) -> Option<Vec<u8>> {
        Some(match self {
            FromFront::Subtitles { name, content } => {
                if name.len() > NAME_MAX || content.len() > MAX_FILE as usize {
                    return None;
                }
                let mut p = Vec::with_capacity(2 + name.len() + content.len());
                p.extend_from_slice(&(name.len() as u16).to_le_bytes());
                p.extend_from_slice(name.as_bytes());
                p.extend_from_slice(content);
                frame(1, &p)
            }
            FromFront::Cancel => frame(2, &[]),
            FromFront::Quit => frame(3, &[]),
        })
    }

    fn decode(kind: u8, p: &[u8]) -> Result<FromFront, Wrong> {
        Ok(match (kind, p) {
            (1, &[a, b, ref rest @ ..]) => {
                let len = usize::from(u16::from_le_bytes([a, b]));
                if len > NAME_MAX || len > rest.len() || rest.len() - len > MAX_FILE as usize {
                    return Err(Wrong);
                }
                let name = String::from(core::str::from_utf8(&rest[..len]).map_err(|_| Wrong)?);
                FromFront::Subtitles { name, content: rest[len..].to_vec() }
            }
            (2, []) => FromFront::Cancel,
            (3, []) => FromFront::Quit,
            _ => return Err(Wrong),
        })
    }
}

/// Collects the bytes of a pipe into messages. After `Wrong` the pipe is of no more use.
pub struct Inbox {
    bytes: Vec<u8>,
    longest: usize,
}

impl Inbox {
    /// The front's side: what the player says.
    pub fn from_player() -> Inbox {
        Inbox { bytes: Vec::new(), longest: FROM_PLAYER_MAX }
    }

    /// The player's side.
    pub fn from_front() -> Inbox {
        Inbox { bytes: Vec::new(), longest: FROM_FRONT_MAX }
    }

    /// Whether a message has begun to arrive and is not whole yet.
    pub fn is_partial(&self) -> bool {
        !self.bytes.is_empty()
    }

    pub fn add(&mut self, bytes: &[u8]) {
        self.bytes.extend_from_slice(bytes);
    }

    /// The next whole message as kind and payload. A length is checked before its bytes are waited for.
    fn next<T>(&mut self, decode: impl FnOnce(u8, &[u8]) -> Result<T, Wrong>) -> Result<Option<T>, Wrong> {
        let [kind, a, b, c, d, ..] = self.bytes[..] else { return Ok(None) };
        let len = u32::from_le_bytes([a, b, c, d]) as usize;
        if len > self.longest {
            return Err(Wrong);
        }
        let Some(payload) = self.bytes.get(HEADER..HEADER + len) else { return Ok(None) };
        let message = decode(kind, payload)?;
        self.bytes.drain(..HEADER + len);
        Ok(Some(message))
    }

    pub fn next_from_player(&mut self) -> Result<Option<FromPlayer>, Wrong> {
        self.next(FromPlayer::decode)
    }

    pub fn next_from_front(&mut self) -> Result<Option<FromFront>, Wrong> {
        self.next(FromFront::decode)
    }
}

#[cfg(test)]
mod tests {
    use super::*;

    const FROM_PLAYER: [FromPlayer; 11] = [
        FromPlayer::Needs { picture: Some(CodecId::H265), sound: true },
        FromPlayer::Position { at_ms: 1, total_ms: u32::MAX },
        FromPlayer::Ready,
        FromPlayer::Failed(Failure::NoH265),
        FromPlayer::OpenFilm,
        FromPlayer::OpenSubtitles,
        FromPlayer::Subtitles(true),
        FromPlayer::Volume { level: 100, muted: true },
        FromPlayer::Stats { shown: 7, dropped: u32::MAX, sound: true, underruns: 3, full: true },
        FromPlayer::Failed(Failure::NotRestricted),
        FromPlayer::Playing { window: i32::MIN, on: true },
    ];

    #[test]
    fn what_is_sent_arrives_also_byte_by_byte() {
        let bytes: Vec<u8> = FROM_PLAYER.iter().flat_map(|m| m.encode()).collect();
        let mut inbox = Inbox::from_player();
        let mut got = Vec::new();
        for b in bytes {
            inbox.add(&[b]);
            while let Some(m) = inbox.next_from_player().unwrap() {
                got.push(m);
            }
        }
        assert_eq!(got, FROM_PLAYER);
    }

    #[test]
    fn the_front_sends_files_with_their_names() {
        let messages = [
            FromFront::Subtitles { name: String::from("phim.srt"), content: alloc::vec![b'x'; 100_000] },
            FromFront::Cancel,
            FromFront::Quit,
        ];
        let mut inbox = Inbox::from_front();
        for m in &messages {
            inbox.add(&m.encode().unwrap());
        }
        for m in messages {
            assert_eq!(inbox.next_from_front(), Ok(Some(m)));
        }
        assert_eq!(inbox.next_from_front(), Ok(None));
        let long = FromFront::Subtitles { name: "n".repeat(NAME_MAX + 1), content: Vec::new() };
        assert_eq!(long.encode(), None);
    }

    #[test]
    fn wrong_messages_are_refused() {
        let wrong: [&[u8]; 12] = [
            // a decoder for pictures that there is none of
            &[10, 2, 0, 0, 0, 3, 0],
            &[0, 0, 0, 0, 0],
            &[11, 0, 0, 0, 0],
            // the playing message with a byte too few, one too many and a flag that is neither
            &[8, 4, 0, 0, 0, 1, 0, 0, 0],
            &[8, 6, 0, 0, 0, 1, 0, 0, 0, 1, 0],
            &[8, 5, 0, 0, 0, 1, 0, 0, 0, 2],
            // a length the player never sends, refused before its bytes arrive
            &[1, 15, 0, 0, 0],
            &[1, 255, 255, 255, 255],
            &[1, 1, 0, 0, 0, 0],
            &[2, 1, 0, 0, 0, 9],
            &[6, 2, 0, 0, 0, 101, 0],
            &[5, 1, 0, 0, 0, 2],
        ];
        for bytes in wrong {
            let mut inbox = Inbox::from_player();
            inbox.add(bytes);
            assert_eq!(inbox.next_from_player(), Err(Wrong), "{bytes:?}");
        }
        for bytes in [&[1, 1, 0, 0, 0, 0][..], &[1, 3, 0, 0, 0, 2, 0, b'a'], &[1, 3, 0, 0, 0, 1, 0, 0xFF]] {
            let mut inbox = Inbox::from_front();
            inbox.add(bytes);
            assert_eq!(inbox.next_from_front(), Err(Wrong), "{bytes:?}");
        }
    }

    /// Random bytes and damaged messages: no panic, and whatever is read encodes to what it was.
    #[test]
    fn noise_does_no_harm() {
        let mut seed = 0x2545_F491_4F6C_DD1Du64;
        let mut random = move |n: u64| {
            seed ^= seed << 13;
            seed ^= seed >> 7;
            seed ^= seed << 17;
            seed % n
        };
        for _ in 0..200_000 {
            let mut bytes = FROM_PLAYER[random(11) as usize].encode();
            for _ in 0..random(4) {
                let at = random(bytes.len() as u64) as usize;
                bytes[at] = random(if at == 0 { 12 } else { 256 }) as u8;
            }
            bytes.truncate(1 + random(bytes.len() as u64 + 4) as usize);
            let mut inbox = Inbox::from_player();
            inbox.add(&bytes);
            if let Ok(Some(m)) = inbox.next_from_player() {
                assert!(bytes.starts_with(&m.encode()));
            }
            let mut inbox = Inbox::from_front();
            inbox.add(&bytes);
            let _ = inbox.next_from_front();
        }
    }
}
