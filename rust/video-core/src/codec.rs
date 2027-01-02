//! What the player and a decoder of the codec add-on say to each other (docs/apps/video.md, "The codec add-on"). The
//! decoder is a program of its own, one for each stream, that runs FFmpeg's libraries on a stranger's data, so it may
//! have been taken over: the player checks every number it sends and takes nothing else from it.
//!
//! Both directions are messages of one byte of kind, four bytes of length (little endian) and that many bytes. The
//! player sends one request (`Config`, `Packet`, `Flush`, `End`) and reads until the decoder answers `Done` or
//! `Failed`; while it reads it may send `Release`. Pictures do not go through the pipe: they are written into slots of
//! shared memory, in the layout of `Layout`, which both sides compute from the size alone.

use alloc::vec::Vec;

const HEADER: usize = 5;

/// Slots of the picture memory. The player copies a picture out as soon as it is told of it, so two are enough.
pub const SLOTS: u8 = 2;
/// The largest picture that is taken, in pixels per side.
pub const WIDTH_MAX: u32 = 4096;
pub const HEIGHT_MAX: u32 = 2304;
/// Bytes of one slot: the largest picture at 10 bits, rounded up to whole 64 KiB.
pub const SLOT_BYTES: usize = (WIDTH_MAX as usize * HEIGHT_MAX as usize * 3 + 0xFFFF) & !0xFFFF;
/// Bytes of the whole picture memory. Pages are only used once a picture is written to them.
pub const MEMORY_BYTES: usize = SLOT_BYTES * SLOTS as usize;

/// The longest set-up data of a codec (avcC, hvcC, AudioSpecificConfig).
pub const CONFIG_MAX: usize = 64 << 10;
/// The longest packet of a film.
pub const PACKET_MAX: usize = 16 << 20;
/// Most frames of stereo sound in one message.
pub const SOUND_FRAMES_MAX: usize = 8192;
/// Sample rates that are believed.
pub const RATES: core::ops::RangeInclusive<u32> = 4_000..=192_000;

/// The codecs of the add-on, with the number the decoder is started with.
#[derive(Clone, Copy, Debug, PartialEq, Eq)]
pub enum CodecId {
    H264 = 1,
    H265 = 2,
    Aac = 3,
}

impl CodecId {
    pub fn from_number(n: u32) -> Option<CodecId> {
        match n {
            1 => Some(CodecId::H264),
            2 => Some(CodecId::H265),
            3 => Some(CodecId::Aac),
            _ => None,
        }
    }

    pub fn is_picture(self) -> bool {
        self != CodecId::Aac
    }
}

/// Why a request failed.
#[derive(Clone, Copy, Debug, PartialEq, Eq)]
pub enum CodecError {
    /// The data is damaged; the next request may work.
    Damaged = 1,
    TooLarge = 2,
    NoMemory = 3,
    /// A form that is not taken: another chroma layout or depth.
    Unsupported = 4,
    /// The libraries are of another major version than the decoder was built for.
    Version = 5,
    /// The decoder could not give up its rights, and so it read nothing.
    NotRestricted = 6,
}

impl CodecError {
    fn from_number(n: u8) -> Option<CodecError> {
        use CodecError::*;
        [Damaged, TooLarge, NoMemory, Unsupported, Version, NotRestricted].into_iter().find(|&e| e as u8 == n)
    }
}

/// The other side sent something that is not a message.
#[derive(Clone, Copy, Debug, PartialEq, Eq)]
pub struct Wrong;

/// Where the three planes of a 4:2:0 picture lie in a slot, without gaps between rows or planes.
#[derive(Clone, Copy, Debug, PartialEq, Eq)]
pub struct Layout {
    pub width: usize,
    pub height: usize,
    pub chroma_width: usize,
    pub chroma_height: usize,
    /// Bytes of a sample: 1 for 8 bits, 2 for 10.
    pub bytes: usize,
}

impl Layout {
    /// `None` for a size or depth that is not taken.
    pub fn new(width: u32, height: u32, bits: u8) -> Option<Layout> {
        let bytes = match bits {
            8 => 1,
            10 => 2,
            _ => return None,
        };
        if !(1..=WIDTH_MAX).contains(&width) || !(1..=HEIGHT_MAX).contains(&height) {
            return None;
        }
        let (width, height) = (width as usize, height as usize);
        Some(Layout { width, height, chroma_width: width.div_ceil(2), chroma_height: height.div_ceil(2), bytes })
    }

    /// Bytes of the plane of brightness, and of one plane of colour.
    pub fn plane_bytes(&self) -> (usize, usize) {
        (self.width * self.height * self.bytes, self.chroma_width * self.chroma_height * self.bytes)
    }

    /// Bytes of the whole picture; never more than `SLOT_BYTES`.
    pub fn len(&self) -> usize {
        let (y, c) = self.plane_bytes();
        y + 2 * c
    }
}

/// What a picture message says.
#[derive(Clone, Copy, Debug, PartialEq, Eq)]
pub struct PictureInfo {
    pub time: i64,
    pub slot: u8,
    pub width: u16,
    pub height: u16,
    /// 8 or 10.
    pub bits: u8,
    /// The number of ITU-T H.273, as the stream states it; 2 when it does not.
    pub matrix: u8,
    pub full_range: bool,
}

/// What the player asks.
#[derive(Clone, Copy, Debug, PartialEq, Eq)]
pub enum ToDecoder<'a> {
    /// The codec's set-up data as the container has it, possibly empty. Sent once, first.
    Config(&'a [u8]),
    Packet { time: i64, data: &'a [u8] },
    /// Forget everything before a jump.
    Flush,
    /// The film is at its end: give what is still held back.
    End,
    /// The picture in this slot was copied out.
    Release(u8),
}

/// What the decoder answers.
#[derive(Clone, Copy, Debug, PartialEq, Eq)]
pub enum FromDecoder<'a> {
    /// The rights are gone: it may be given the film's data.
    Ready,
    /// The codec is open. The rate of the sound, or 0 for pictures.
    Opened { rate: u32 },
    Picture(PictureInfo),
    /// Interleaved 16-bit stereo, little endian.
    Sound { rate: u32, samples: &'a [u8] },
    Done,
    Failed(CodecError),
}

/// The rate of the sound that an AAC AudioSpecificConfig announces (ISO/IEC 14496-3): FFmpeg does not say it before
/// it has decoded a frame, and the player needs it to open the loudspeaker. With band replication signalled in front
/// (object type 5 or 29) it is the doubled rate. `None` for bytes that are too short or an index without a rate.
pub fn aac_rate(config: &[u8]) -> Option<u32> {
    const RATES_BY_INDEX: [u32; 13] =
        [96_000, 88_200, 64_000, 48_000, 44_100, 32_000, 24_000, 22_050, 16_000, 12_000, 11_025, 8_000, 7_350];
    let mut at = 0;
    let mut bits = |count: usize| {
        let mut value = 0u32;
        for _ in 0..count {
            let byte = config.get(at / 8)?;
            value = value << 1 | u32::from(byte >> (7 - at % 8) & 1);
            at += 1;
        }
        Some(value)
    };
    let mut object = bits(5)?;
    if object == 31 {
        object = 32 + bits(6)?;
    }
    let rate = |bits: &mut dyn FnMut(usize) -> Option<u32>| match bits(4)? {
        15 => bits(24),
        index => RATES_BY_INDEX.get(index as usize).copied(),
    };
    let core = rate(&mut bits)?;
    let announced = if object == 5 || object == 29 {
        bits(4)?; // the channels
        rate(&mut bits)?
    } else {
        core
    };
    RATES.contains(&announced).then_some(announced)
}

/// The head of a message: kind and length.
pub fn header(kind: u8, len: usize) -> [u8; HEADER] {
    let [a, b, c, d] = (len as u32).to_le_bytes();
    [kind, a, b, c, d]
}

fn frame(kind: u8, parts: &[&[u8]]) -> Vec<u8> {
    let len = parts.iter().map(|p| p.len()).sum();
    let mut out = Vec::with_capacity(HEADER + len);
    out.extend_from_slice(&header(kind, len));
    for part in parts {
        out.extend_from_slice(part);
    }
    out
}

impl<'a> ToDecoder<'a> {
    /// `None` for set-up data or a packet that is too long.
    pub fn encode(self) -> Option<Vec<u8>> {
        Some(match self {
            ToDecoder::Config(data) if data.len() <= CONFIG_MAX => frame(1, &[data]),
            ToDecoder::Packet { time, data } if data.len() <= PACKET_MAX => frame(2, &[&time.to_le_bytes(), data]),
            ToDecoder::Config(_) | ToDecoder::Packet { .. } => return None,
            ToDecoder::Flush => frame(3, &[]),
            ToDecoder::End => frame(4, &[]),
            ToDecoder::Release(slot) => frame(5, &[&[slot]]),
        })
    }

    fn decode(kind: u8, p: &'a [u8]) -> Result<ToDecoder<'a>, Wrong> {
        Ok(match (kind, p) {
            (1, data) => ToDecoder::Config(data),
            (2, p) if p.len() >= 8 => {
                let (time, data) = p.split_at(8);
                ToDecoder::Packet { time: i64::from_le_bytes(time.try_into().map_err(|_| Wrong)?), data }
            }
            (3, []) => ToDecoder::Flush,
            (4, []) => ToDecoder::End,
            (5, &[slot]) if slot < SLOTS => ToDecoder::Release(slot),
            _ => return Err(Wrong),
        })
    }

    /// The longest payload of a message of this kind.
    fn longest(kind: u8) -> usize {
        match kind {
            1 => CONFIG_MAX,
            2 => 8 + PACKET_MAX,
            5 => 1,
            _ => 0,
        }
    }
}

const PICTURE_BYTES: usize = 8 + 1 + 2 + 2 + 3;

impl<'a> FromDecoder<'a> {
    /// `None` for more sound than one message takes.
    pub fn encode(self) -> Option<Vec<u8>> {
        Some(match self {
            FromDecoder::Ready => frame(1, &[]),
            FromDecoder::Opened { rate } => frame(2, &[&rate.to_le_bytes()]),
            FromDecoder::Picture(i) => frame(
                3,
                &[
                    &i.time.to_le_bytes(),
                    &[i.slot],
                    &i.width.to_le_bytes(),
                    &i.height.to_le_bytes(),
                    &[i.bits, i.matrix, u8::from(i.full_range)],
                ],
            ),
            FromDecoder::Sound { rate, samples } => {
                if samples.len() > SOUND_FRAMES_MAX * 4 || samples.len() % 4 != 0 {
                    return None;
                }
                frame(4, &[&rate.to_le_bytes(), samples])
            }
            FromDecoder::Done => frame(5, &[]),
            FromDecoder::Failed(e) => frame(6, &[&[e as u8]]),
        })
    }

    fn decode(kind: u8, p: &'a [u8]) -> Result<FromDecoder<'a>, Wrong> {
        let rate = |b: &[u8]| b.try_into().map(u32::from_le_bytes).map_err(|_| Wrong);
        Ok(match (kind, p) {
            (1, []) => FromDecoder::Ready,
            (2, p) => {
                let rate = rate(p)?;
                if rate != 0 && !RATES.contains(&rate) {
                    return Err(Wrong);
                }
                FromDecoder::Opened { rate }
            }
            (3, p) if p.len() == PICTURE_BYTES => {
                let info = PictureInfo {
                    time: i64::from_le_bytes(p[..8].try_into().map_err(|_| Wrong)?),
                    slot: p[8],
                    width: u16::from_le_bytes([p[9], p[10]]),
                    height: u16::from_le_bytes([p[11], p[12]]),
                    bits: p[13],
                    matrix: p[14],
                    full_range: match p[15] {
                        0 => false,
                        1 => true,
                        _ => return Err(Wrong),
                    },
                };
                let size = Layout::new(u32::from(info.width), u32::from(info.height), info.bits);
                if info.slot >= SLOTS || size.is_none() {
                    return Err(Wrong);
                }
                FromDecoder::Picture(info)
            }
            (4, p) if p.len() >= 4 => {
                let (head, samples) = p.split_at(4);
                let rate = rate(head)?;
                if !RATES.contains(&rate) || samples.len() % 4 != 0 {
                    return Err(Wrong);
                }
                FromDecoder::Sound { rate, samples }
            }
            (5, []) => FromDecoder::Done,
            (6, &[e]) => FromDecoder::Failed(CodecError::from_number(e).ok_or(Wrong)?),
            _ => return Err(Wrong),
        })
    }

    fn longest(kind: u8) -> usize {
        match kind {
            2 => 4,
            3 => PICTURE_BYTES,
            4 => 4 + SOUND_FRAMES_MAX * 4,
            6 => 1,
            _ => 0,
        }
    }
}

/// Collects the bytes of a pipe into messages. After `Wrong` the pipe is of no more use.
#[derive(Default)]
pub struct Stream {
    bytes: Vec<u8>,
    /// Bytes at the front that belong to the message that was handed out last.
    used: usize,
}

impl Stream {
    pub fn add(&mut self, bytes: &[u8]) {
        self.bytes.drain(..self.used);
        self.used = 0;
        self.bytes.extend_from_slice(bytes);
    }

    /// Kind and payload of the next whole message. A length is checked before its bytes are waited for.
    fn next(&mut self, longest: fn(u8) -> usize) -> Result<Option<(u8, &[u8])>, Wrong> {
        let rest = &self.bytes[self.used..];
        let [kind, a, b, c, d, ..] = *rest else { return Ok(None) };
        let len = u32::from_le_bytes([a, b, c, d]) as usize;
        if len > longest(kind) {
            return Err(Wrong);
        }
        let start = self.used + HEADER;
        if self.bytes.len() < start + len {
            return Ok(None);
        }
        self.used = start + len;
        Ok(Some((kind, &self.bytes[start..start + len])))
    }

    /// The decoder's side: what the player asks.
    pub fn next_to_decoder(&mut self) -> Result<Option<ToDecoder<'_>>, Wrong> {
        match self.next(ToDecoder::longest)? {
            Some((kind, p)) => ToDecoder::decode(kind, p).map(Some),
            None => Ok(None),
        }
    }

    /// The player's side.
    pub fn next_from_decoder(&mut self) -> Result<Option<FromDecoder<'_>>, Wrong> {
        match self.next(FromDecoder::longest)? {
            Some((kind, p)) => FromDecoder::decode(kind, p).map(Some),
            None => Ok(None),
        }
    }
}

#[cfg(test)]
mod tests {
    use super::*;

    const PICTURE: PictureInfo =
        PictureInfo { time: -5, slot: 1, width: 1920, height: 1080, bits: 10, matrix: 9, full_range: false };

    fn from_decoder() -> [Vec<u8>; 6] {
        [
            FromDecoder::Ready,
            FromDecoder::Opened { rate: 48_000 },
            FromDecoder::Picture(PICTURE),
            FromDecoder::Sound { rate: 44_100, samples: &[1, 2, 3, 4] },
            FromDecoder::Done,
            FromDecoder::Failed(CodecError::Version),
        ]
        .map(|m| m.encode().unwrap())
    }

    fn to_decoder() -> [Vec<u8>; 5] {
        [
            ToDecoder::Config(&[1, 2, 3]),
            ToDecoder::Packet { time: i64::MIN, data: &[9; 100] },
            ToDecoder::Flush,
            ToDecoder::End,
            ToDecoder::Release(1),
        ]
        .map(|m| m.encode().unwrap())
    }

    #[test]
    fn what_is_sent_arrives_also_byte_by_byte() {
        let mut stream = Stream::default();
        let mut got = 0;
        for message in from_decoder() {
            for &b in &message {
                stream.add(&[b]);
                if let Some(m) = stream.next_from_decoder().unwrap() {
                    assert_eq!(m.encode().unwrap(), message);
                    got += 1;
                }
            }
        }
        assert_eq!(got, 6);
        let mut stream = Stream::default();
        let all: Vec<u8> = to_decoder().concat();
        stream.add(&all);
        for message in to_decoder() {
            assert_eq!(stream.next_to_decoder().unwrap().unwrap().encode().unwrap(), message);
        }
        assert_eq!(stream.next_to_decoder(), Ok(None));
    }

    #[test]
    fn numbers_out_of_range_are_refused() {
        let refused = |info: PictureInfo| {
            let mut stream = Stream::default();
            stream.add(&FromDecoder::Picture(info).encode().unwrap());
            assert_eq!(stream.next_from_decoder(), Err(Wrong), "{info:?}");
        };
        refused(PictureInfo { slot: SLOTS, ..PICTURE });
        refused(PictureInfo { width: 0, ..PICTURE });
        refused(PictureInfo { width: WIDTH_MAX as u16 + 1, ..PICTURE });
        refused(PictureInfo { height: u16::MAX, ..PICTURE });
        refused(PictureInfo { bits: 12, ..PICTURE });
        for bytes in [
            // an unknown kind, a length that is never sent, a rate that is not believed, half a frame of sound
            &[0, 0, 0, 0, 0][..],
            &[5, 1, 0, 0, 0],
            &[4, 255, 255, 255, 255],
            &[2, 4, 0, 0, 0, 1, 0, 0, 0],
            &[4, 6, 0, 0, 0, 0x80, 0xBB, 0, 0, 1, 2],
            &[6, 1, 0, 0, 0, 0],
        ] {
            let mut stream = Stream::default();
            stream.add(bytes);
            assert_eq!(stream.next_from_decoder(), Err(Wrong), "{bytes:?}");
        }
        let mut stream = Stream::default();
        stream.add(&[5, 1, 0, 0, 0, SLOTS]);
        assert_eq!(stream.next_to_decoder(), Err(Wrong));
        assert_eq!(ToDecoder::Config(&[0; CONFIG_MAX + 1]).encode(), None);
    }

    #[test]
    fn the_rate_of_aac_is_read_from_its_set_up() {
        // AAC LC, 48 kHz stereo, as FFmpeg writes it; 44.1 kHz; a rate written out in 24 bits
        assert_eq!(aac_rate(&[0x11, 0x90, 0x56, 0xE5, 0x00]), Some(48_000));
        assert_eq!(aac_rate(&[0x12, 0x10]), Some(44_100));
        assert_eq!(aac_rate(&[0x17, 0x80, 0x5D, 0xC0, 0x10]), Some(48_000));
        // band replication in front: 22.05 kHz becomes 44.1
        assert_eq!(aac_rate(&[0x2B, 0x92, 0x08, 0x00]), Some(44_100));
        assert_eq!(aac_rate(&[0x11]), None);
        assert_eq!(aac_rate(&[0x16, 0x90]), None, "index 13 has no rate");
    }

    #[test]
    fn the_largest_picture_fits_a_slot() {
        let layout = Layout::new(WIDTH_MAX, HEIGHT_MAX, 10).unwrap();
        assert!(layout.len() <= SLOT_BYTES);
        assert_eq!(Layout::new(3, 3, 8).unwrap().len(), 9 + 4 + 4);
    }

    /// Random bytes and damaged messages: no panic, and whatever is read encodes to what it was.
    #[test]
    fn noise_does_no_harm() {
        let mut seed = 0x9E37_79B9_7F4A_7C15u64;
        let mut random = move |n: u64| {
            seed ^= seed << 13;
            seed ^= seed >> 7;
            seed ^= seed << 17;
            seed % n
        };
        for _ in 0..100_000 {
            let mut bytes = from_decoder()[random(6) as usize].clone();
            for _ in 0..random(4) {
                let at = random(bytes.len() as u64) as usize;
                bytes[at] = random(if at == 0 { 8 } else { 256 }) as u8;
            }
            bytes.truncate(1 + random(bytes.len() as u64 + 4) as usize);
            let mut stream = Stream::default();
            stream.add(&bytes);
            if let Ok(Some(m)) = stream.next_from_decoder() {
                assert!(bytes.starts_with(&m.encode().unwrap()));
            }
            let mut stream = Stream::default();
            stream.add(&bytes);
            let _ = stream.next_to_decoder();
        }
    }
}
