//! Text subtitles: .srt and .vtt files, and the text inside subtitle packets of a media file. Everything becomes
//! plain text; styles, colours and positions are dropped.

use crate::media::Codec;
use crate::source::be16;
use alloc::borrow::Cow;
use alloc::string::String;
use alloc::vec::Vec;

/// One subtitle: `text` (lines separated by '\n') shown from `start` until `end`, in microseconds.
#[derive(Clone, Debug, PartialEq, Eq)]
pub struct Cue {
    pub start: i64,
    pub end: i64,
    pub text: String,
}

/// Largest subtitle file an app should load; the longest films have about 200 KB.
pub const MAX_FILE: u64 = 4 << 20;

/// Read a .srt or .vtt file. Anything that is not a subtitle is skipped, so a damaged file gives what is left
/// of it. The result is sorted by start time.
pub fn parse(file: &[u8]) -> Vec<Cue> {
    let text = decode(file);
    let mut cues: Vec<Cue> = Vec::new();
    let mut current: Option<Cue> = None;
    let mut lines = text.split('\n').map(|l| l.strip_suffix('\r').unwrap_or(l)).peekable();
    while let Some(line) = lines.next() {
        if let Some((start, end)) = timing(line) {
            finish(current.replace(Cue { start, end, text: String::new() }), &mut cues);
        } else if line.trim().is_empty() {
            // some files have empty lines inside a subtitle: it ends only where the next one begins
            if starts_block(lines.peek().copied()) {
                finish(current.take(), &mut cues);
            } else if let Some(cue) = &mut current {
                cue.text.push('\n');
            }
        } else if let Some(cue) = &mut current {
            // the number line of the next subtitle, when the empty line before it is missing
            let number = line.trim().bytes().all(|c| c.is_ascii_digit());
            if number && lines.peek().is_some_and(|l| timing(l).is_some()) {
                continue;
            }
            cue.text.push_str(line);
            cue.text.push('\n');
        }
    }
    finish(current, &mut cues);
    cues.sort_by_key(|c| c.start);
    cues
}

/// Whether a line after an empty one begins something other than more text of the same subtitle.
fn starts_block(line: Option<&str>) -> bool {
    line.is_none_or(|l| {
        let l = l.trim();
        let block = matches!(l.split(' ').next(), Some("NOTE" | "STYLE" | "REGION"));
        block || !l.is_empty() && l.bytes().all(|c| c.is_ascii_digit()) || timing(l).is_some()
    })
}

fn finish(cue: Option<Cue>, cues: &mut Vec<Cue>) {
    if let Some(mut cue) = cue {
        cue.text = plain(&cue.text);
        if !cue.text.is_empty() && cue.end > cue.start {
            cues.push(cue);
        }
    }
}

/// The subtitles to show at `time`, oldest first. `cues` must be sorted by start time, as `parse` returns them.
pub fn at(cues: &[Cue], time: i64) -> impl Iterator<Item = &Cue> {
    let started = cues.partition_point(|c| c.start <= time);
    cues[..started].iter().filter(move |c| time < c.end)
}

/// The text of a subtitle packet. Empty for codecs that hold pictures instead of text.
pub fn packet_text(codec: Codec, data: &[u8]) -> String {
    match codec {
        Codec::SubRip | Codec::WebVtt => plain(&String::from_utf8_lossy(data)),
        Codec::MovText => {
            // a 16-bit length, the text, then style boxes
            let len = be16(data, 0).map_or(0, usize::from);
            let body = data.get(2..).unwrap_or_default();
            clean(&decode(&body[..len.min(body.len())]))
        }
        Codec::Ass => {
            // ReadOrder, Layer, Style, Name, MarginL, MarginR, MarginV, Effect, Text
            let line = String::from_utf8_lossy(data);
            let text = line.splitn(9, ',').nth(8).unwrap_or_default();
            plain(&text.replace("\\N", "\n").replace("\\n", "\n").replace("\\h", " "))
        }
        _ => String::new(),
    }
}

/// "00:01:02,500 --> 00:01:05,000 ..." in microseconds. WebVTT writes a dot and may leave the hours out.
fn timing(line: &str) -> Option<(i64, i64)> {
    let (start, rest) = line.split_once("-->")?;
    Some((clock(start.trim())?, clock(rest.split_whitespace().next()?)?))
}

fn clock(s: &str) -> Option<i64> {
    let (whole, fraction) = s.split_once([',', '.']).unwrap_or((s, ""));
    let mut seconds = 0i64;
    let mut parts = 0;
    for part in whole.split(':') {
        let n: u32 = part.trim().parse().ok()?;
        seconds = seconds.checked_mul(60)?.checked_add(i64::from(n))?;
        parts += 1;
    }
    if !(2..=3).contains(&parts) || !fraction.bytes().all(|c| c.is_ascii_digit()) {
        return None;
    }
    let digits = fraction.bytes().chain(core::iter::repeat(b'0')).take(6);
    let micros = digits.fold(0, |v, c| v * 10 + i64::from(c - b'0'));
    seconds.checked_mul(1_000_000)?.checked_add(micros)
}

/// Remove <tags> and {\codes}, and resolve the few character names in use.
fn plain(s: &str) -> String {
    let mut out = String::with_capacity(s.len());
    let mut rest = s;
    while let Some(c) = rest.chars().next() {
        let skip = match c {
            // a tag starts with a letter, a slash or, in karaoke text, a time; "a < b" is text
            '<' if rest[1..].starts_with(|c: char| c.is_ascii_alphanumeric() || c == '/') => rest.find('>'),
            '{' if rest[1..].starts_with('\\') => rest.find('}'),
            _ => None,
        };
        if let Some(end) = skip {
            rest = &rest[end + 1..];
            continue;
        }
        const NAMES: [(&str, &str); 7] = [
            ("&amp;", "&"),
            ("&lt;", "<"),
            ("&gt;", ">"),
            ("&nbsp;", " "),
            ("&quot;", "\""),
            ("&lrm;", ""),
            ("&rlm;", ""),
        ];
        if let Some((name, value)) = NAMES.iter().find(|n| rest.starts_with(n.0)) {
            out.push_str(value);
            rest = &rest[name.len()..];
            continue;
        }
        out.push(c);
        rest = &rest[c.len_utf8()..];
    }
    clean(&out)
}

/// Trim every line and drop the empty ones.
fn clean(s: &str) -> String {
    let mut out = String::with_capacity(s.len());
    for line in s.split(['\n', '\r']).map(str::trim).filter(|l| !l.is_empty()) {
        if !out.is_empty() {
            out.push('\n');
        }
        out.push_str(line);
    }
    out
}

/// The characters of Windows-1252 from 0x80 to 0x9F; the rest of that code page equals Unicode.
const WINDOWS_1252: [char; 32] = [
    '€', '\u{81}', '‚', 'ƒ', '„', '…', '†', '‡', 'ˆ', '‰', 'Š', '‹', 'Œ', '\u{8D}', 'Ž', '\u{8F}', //
    '\u{90}', '‘', '’', '“', '”', '•', '–', '—', '˜', '™', 'š', '›', 'œ', '\u{9D}', 'ž', 'Ÿ',
];

/// Text in UTF-8 or UTF-16 (told by its byte order mark). A file that is neither is read as Windows-1252, the
/// usual encoding of old subtitle files.
fn decode(b: &[u8]) -> Cow<'_, str> {
    let wide = |b: &[u8], unit: fn([u8; 2]) -> u16| {
        let units = b.chunks_exact(2).map(|c| unit([c[0], c[1]]));
        char::decode_utf16(units).map(|c| c.unwrap_or('\u{FFFD}')).collect::<String>().into()
    };
    match b {
        [0xEF, 0xBB, 0xBF, rest @ ..] => String::from_utf8_lossy(rest),
        [0xFF, 0xFE, rest @ ..] => wide(rest, u16::from_le_bytes),
        [0xFE, 0xFF, rest @ ..] => wide(rest, u16::from_be_bytes),
        _ => match core::str::from_utf8(b) {
            Ok(s) => s.into(),
            Err(_) => b
                .iter()
                .map(|&c| if (0x80..0xA0).contains(&c) { WINDOWS_1252[usize::from(c) - 0x80] } else { char::from(c) })
                .collect::<String>()
                .into(),
        },
    }
}

#[cfg(test)]
mod tests {
    use super::*;

    fn texts(file: &str) -> Vec<(i64, i64, String)> {
        parse(file.as_bytes()).into_iter().map(|c| (c.start / 1000, c.end / 1000, c.text)).collect()
    }
    fn one(start: i64, end: i64, text: &str) -> (i64, i64, String) {
        (start, end, text.into())
    }

    #[test]
    fn srt() {
        let file = "1\r\n00:00:01,000 --> 00:00:02,500\r\n<i>Hello</i>,\r\nyou\r\n\r\n\
            2\r\n01:00:03,04 --> 01:00:04,000\r\n{\\an8}Up\r\n";
        assert_eq!(texts(file), [one(1000, 2500, "Hello,\nyou"), one(3_603_040, 3_604_000, "Up")]);
    }

    #[test]
    fn vtt_with_header_notes_and_settings() {
        let file = "WEBVTT - x\n\nSTYLE\n::cue { color: red }\n\n\
            intro\n00:01.000 --> 00:02.000 line:0\n\
            <v Ann>a &lt; b\n\nNOTE not\nshown\n\n00:03.000 --> 00:04.000\nc < d\n";
        assert_eq!(texts(file), [one(1000, 2000, "a < b"), one(3000, 4000, "c < d")]);
    }

    #[test]
    fn empty_lines_and_missing_ones() {
        let file = "1\n00:00:01,000 --> 00:00:02,000\none\n\nstill one\n2\n00:00:03,000 --> 00:00:04,000\n42\n";
        assert_eq!(texts(file), [one(1000, 2000, "one\nstill one"), one(3000, 4000, "42")]);
    }

    #[test]
    fn sorted_overlapping_and_wrong_ones() {
        let file = "00:00:05,000 --> 00:00:09,000\nb\n\n\
            00:00:01,000 --> 00:00:06,000\na\n\n00:00:03,000 --> 00:00:02,000\nx\n";
        let cues = parse(file.as_bytes());
        let shown = |t: i64| at(&cues, t * 1_000_000).map(|c| c.text.as_str()).collect::<Vec<_>>();
        assert_eq!(shown(0), [""; 0]);
        assert_eq!(shown(1), ["a"]);
        assert_eq!(shown(5), ["a", "b"]);
        assert_eq!(shown(6), ["b"]);
        assert_eq!(shown(9), [""; 0]);
    }

    #[test]
    fn encodings() {
        // Vietnamese and French sample text, because the encoding is what is tested
        let srt = "00:00:01,000 --> 00:00:02,000\nTiếng Việt\n";
        let expect = [one(1000, 2000, "Tiếng Việt")];
        let utf16: Vec<u8> = [0xFEFFu16].into_iter().chain(srt.encode_utf16()).flat_map(u16::to_le_bytes).collect();
        let bom = [b"\xEF\xBB\xBF", srt.as_bytes()].concat();
        for file in [srt.as_bytes(), &utf16, &bom] {
            let got: Vec<_> = parse(file).into_iter().map(|c| (c.start / 1000, c.end / 1000, c.text)).collect();
            assert_eq!(got, expect);
        }
        assert_eq!(parse(b"00:00:01,000 --> 00:00:02,000\nd\xE9j\xE0 \x93vu\x94")[0].text, "déjà “vu”");
    }

    #[test]
    fn packets() {
        assert_eq!(packet_text(Codec::SubRip, b"<b>x</b>\r\ny"), "x\ny");
        assert_eq!(packet_text(Codec::MovText, b"\0\x02hi\0\0\0\x0cstyl"), "hi");
        assert_eq!(packet_text(Codec::MovText, b"\0\xFFhi"), "hi");
        assert_eq!(packet_text(Codec::Ass, b"1,0,Default,,0,0,0,,{\\i1}One, two\\Nthree"), "One, two\nthree");
        assert_eq!(packet_text(Codec::Vp8, b"x"), "");
    }

    #[test]
    fn hostile_text_does_not_panic() {
        let clocks = ["99999999999:0:0 --> 1:1:1", "4294967295:59:59.9 --> 1:1"];
        for s in ["<", "{\\", "<b", "-->", "a-->b", "é<é>&"].iter().chain(&clocks) {
            parse(s.as_bytes());
            plain(s);
        }
    }
}
