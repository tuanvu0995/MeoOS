//! Whole-file tests on the small clips in `tests/data` (made with FFmpeg from its test pictures), on files built
//! here byte by byte, and on damaged copies of both. `tools/container-test.py` compares more files with FFmpeg.

use super::*;

const PLAIN: &[u8] = include_bytes!("../tests/data/plain.mp4");
const FRAGMENTED: &[u8] = include_bytes!("../tests/data/fragmented.mp4");
const PCM: &[u8] = include_bytes!("../tests/data/pcm.mov");
const SONG: &[u8] = include_bytes!("../tests/data/song.m4a");
const LIVE: &[u8] = include_bytes!("../tests/data/live.webm");
const INDEXED: &[u8] = include_bytes!("../tests/data/indexed.mkv");

fn open(file: &[u8]) -> Reader<&[u8]> {
    Reader::open(file).unwrap()
}

fn packets(r: &mut Reader<&[u8]>) -> Vec<Packet> {
    let mut out = Vec::new();
    let mut p = Packet::default();
    while r.read(&mut p).unwrap() {
        out.push(p.clone());
    }
    out
}

fn times(packets: &[Packet], track: usize) -> Vec<i64> {
    packets.iter().filter(|p| p.track == track).map(|p| p.time / 1000).collect()
}

#[test]
fn tracks_are_described() {
    let codecs = |f| open(f).tracks().iter().map(|t| t.codec).collect::<Vec<_>>();
    assert_eq!(codecs(PLAIN), [Codec::H264, Codec::Aac]);
    assert_eq!(codecs(FRAGMENTED), [Codec::H264, Codec::Aac]);
    assert_eq!(codecs(LIVE), [Codec::Vp8]);
    assert_eq!(codecs(INDEXED), [Codec::Vp8, Codec::Opus, Codec::SubRip]);
    let pcm = PcmFormat { bits: 16, float: false, big_endian: false, signed: true };
    assert_eq!(codecs(PCM), [Codec::H264, Codec::Pcm(pcm)]);

    let r = open(PLAIN);
    let info = VideoInfo { width: 64, height: 48, display_width: 64, display_height: 48, rotation: 0 };
    assert_eq!(r.tracks()[0].kind, Kind::Video(info));
    assert_eq!(r.tracks()[0].config[0], 1, "an avcC record starts with its version");
    assert_eq!(r.tracks()[1].kind, Kind::Audio(AudioInfo { rate: 16000, channels: 1 }));
    assert_eq!(r.tracks()[1].config[..2], [0x14, 0x08], "AAC-LC, 16 kHz, mono");
    assert!(open(INDEXED).tracks()[1].config.starts_with(b"OpusHead"));
    assert_eq!(open(INDEXED).tracks()[1].preroll, 80_000);
}

#[test]
fn frames_come_in_decoding_order() {
    for f in [PLAIN, FRAGMENTED] {
        let all = packets(&mut open(f));
        let shift = times(&all, 0)[0];
        let t: Vec<i64> = times(&all, 0).iter().map(|t| t - shift).collect();
        assert_eq!(t[..8], [0, 300, 100, 200, 400, 500, 800, 600]);
        assert_eq!(t.len(), 20);
    }
    assert_eq!(times(&packets(&mut open(LIVE)), 0), (0..20).map(|i| i * 100).collect::<Vec<_>>());
    let all = packets(&mut open(INDEXED));
    let text = all.iter().find(|p| p.track == 2).unwrap();
    assert_eq!((text.time, text.duration), (500_000, 500_000));
    assert_eq!(subtitle::packet_text(Codec::SubRip, &text.data), "Hi");
}

#[test]
fn sound_ends_where_the_file_says() {
    // 0.3 s at 16 kHz: AAC frames of 1024 samples, 1024 samples of priming before
    let mut r = open(SONG);
    let all = packets(&mut r);
    let last = all.last().unwrap();
    let samples = |micros: i64| (micros * 16_000 + 500_000) / 1_000_000;
    assert_eq!(all[0].time, -64_000);
    assert_eq!(samples(last.time - all[0].time) + 1024 - 1024 - samples(last.trim_end), 4800);
    assert!(all[..all.len() - 1].iter().all(|p| p.trim_end == 0));
    assert!(packets(&mut open(PLAIN)).iter().filter(|p| p.track == 0).all(|p| p.trim_end == 0));
}

#[test]
fn tags_are_listed() {
    let r = open(SONG);
    let tags = r.mp4_tags();
    let get = |key: &[u8; 4]| tags.iter().find(|t| &t.key == key).map(|t| (t.kind, t.value));
    assert_eq!(get(b"\xA9nam"), Some((1, &b"Test tone"[..])));
    assert_eq!(get(b"\xA9ART"), Some((1, &b"Somebody"[..])));
    assert_eq!(get(b"trkn"), Some((0, &[0, 0, 0, 3, 0, 9, 0, 0][..])));
    assert_eq!(get(b"none"), None);
    assert!(open(LIVE).mp4_tags().is_empty());
}

#[test]
fn uncompressed_sound_comes_in_runs() {
    let all = packets(&mut open(PCM));
    let sound: Vec<_> = all.iter().filter(|p| p.track == 1).collect();
    assert_eq!(sound.iter().map(|p| p.data.len()).sum::<usize>(), 3200, "0.2 s of 16-bit samples at 8 kHz");
    assert!(sound.len() <= 4);
}

#[test]
fn seeking_lands_on_the_key_frame_before() {
    for f in [PLAIN, FRAGMENTED, LIVE, INDEXED] {
        let mut r = open(f);
        let all = packets(&mut r);
        let keys: Vec<i64> = all.iter().filter(|p| p.track == 0 && p.key).map(|p| p.time).collect();
        assert_eq!(keys.len(), 4);
        for time in [-5, 0, 499_999, 500_000, 1_234_567, 1_999_999, i64::MAX, i64::MIN, 700_000] {
            let expect = keys.iter().copied().filter(|&k| k <= time).max().unwrap_or(keys[0]);
            assert_eq!(r.seek(time), Ok(expect), "seek to {time}");
            let rest = packets(&mut r);
            let video: Vec<_> = rest.iter().filter(|p| p.track == 0).collect();
            let from = all.iter().position(|p| p.track == 0 && p.time == expect).unwrap();
            assert_eq!(video, all[from..].iter().filter(|p| p.track == 0).collect::<Vec<_>>());
        }
    }
}

#[test]
fn disabled_tracks_are_left_out() {
    for f in [PLAIN, FRAGMENTED, INDEXED] {
        let mut r = open(f);
        r.enable(0, false);
        r.enable(99, true);
        assert!(packets(&mut r).iter().all(|p| p.track != 0));
        // sound alone is seekable as well
        let at = r.seek(1_000_000).unwrap();
        assert!((900_000..=1_000_000).contains(&at), "{at}");
        assert_eq!(times(&packets(&mut r), 1)[0], at / 1000);
    }
}

#[test]
fn duration_is_stated_or_measured() {
    let mut live = open(LIVE);
    assert_eq!(live.duration(), None);
    // the last frame starts at 1.9 s; the writer may or may not state its length
    assert!((1_900_000..=2_000_000).contains(&live.measure_duration().unwrap()));
    assert_eq!(packets(&mut live).len(), 20, "measuring does not move the reading position");
    for f in [PLAIN, INDEXED] {
        assert!((1_990_000..2_100_000).contains(&open(f).duration().unwrap()));
    }
}

#[test]
fn a_recording_cut_off_anywhere_plays_until_there() {
    let whole = packets(&mut open(LIVE));
    let first = LIVE.windows(4).position(|w| w == [0x1F, 0x43, 0xB6, 0x75]).unwrap();
    let mut count = 0;
    for len in first..LIVE.len() {
        let mut r = open(&LIVE[..len]);
        let some = packets(&mut r);
        assert_eq!(some[..], whole[..some.len()]);
        assert!(some.len() >= count);
        count = some.len();
        r.seek(i64::MAX).unwrap();
        r.measure_duration().unwrap();
    }
    assert_eq!(count, 19);
}

// Files built by hand ------------------------------------------------------------------------------------------

/// An EBML element with a one- or eight-byte size.
fn el(id: u32, body: &[u8]) -> Vec<u8> {
    let mut out: Vec<u8> = id.to_be_bytes().iter().copied().skip_while(|&b| b == 0).collect();
    if body.len() < 127 {
        out.push(0x80 | body.len() as u8);
    } else {
        out.extend((1u64 << 56 | body.len() as u64).to_be_bytes());
    }
    out.extend(body);
    out
}

/// A WebM file with one sound track of 10 ms frames and the given track fields and cluster content.
fn webm(fields: &[u8], cluster: &[u8]) -> Vec<u8> {
    let frame = el(0x23E383, &10_000_000u32.to_be_bytes());
    let mut entry = [el(0xD7, &[1]), el(0x83, &[2]), el(0x86, b"A_MPEG/L3"), frame].concat();
    entry.extend(fields);
    let body = [el(0x1654AE6B, &el(0xAE, &entry)), el(0x1F43B675, cluster)].concat();
    [el(0x1A45DFA3, &el(0x4282, b"webm")), el(0x18538067, &body)].concat()
}

#[test]
fn laced_blocks_are_split() {
    let data: Vec<u8> = (0..).take(3 + 300 + 5).map(|i| i as u8).collect();
    let block = |flags: u8, table: &[u8], data: &[u8]| el(0xA3, &[&[0x81, 0, 0, 0x80 | flags], table, data].concat());
    let xiph = block(0x02, &[2, 3, 255, 45], &data);
    // sizes 3 and 300: the second is stored as a difference of +297 in two bytes
    let ebml = block(0x06, &[2, 0x83, 0x40 | ((297 + 8191) >> 8) as u8, (297 + 8191) as u8], &data);
    for b in [xiph, ebml] {
        let file = webm(&[], &[el(0xE7, &[100]), b].concat());
        let all = packets(&mut open(&file));
        assert_eq!(all.iter().map(|p| p.data.len()).collect::<Vec<_>>(), [3, 300, 5]);
        assert_eq!(times(&all, 0), [100, 110, 120]);
        assert_eq!(all.iter().flat_map(|p| p.data.clone()).collect::<Vec<_>>(), data);
    }
    let fixed = webm(&[], &[el(0xE7, &[0]), block(0x04, &[3], &data[..12])].concat());
    assert_eq!(packets(&mut open(&fixed)).iter().map(|p| p.data.len()).collect::<Vec<_>>(), [3, 3, 3, 3]);
}

#[test]
fn content_encodings() {
    let encoding = |fields: Vec<u8>| el(0x6D80, &el(0x6240, &fields));
    let cluster = [el(0xE7, &[0]), el(0xA3, &[0x81, 0, 0, 0x80, 9, 9])].concat();
    let stripped = webm(&encoding(el(0x5034, &[el(0x4254, &[3]), el(0x4255, &[1, 2])].concat())), &cluster);
    assert_eq!(packets(&mut open(&stripped))[0].data, [1, 2, 9, 9]);
    let zlib = webm(&encoding(el(0x5034, &el(0x4254, &[0]))), &cluster);
    assert_eq!(open(&zlib).tracks()[0].codec, Codec::Unknown);
    let secret = webm(&encoding(el(0x5033, &[1])), &cluster);
    let mut r = open(&secret);
    assert!(r.tracks()[0].encrypted);
    r.enable(0, true);
    assert!(packets(&mut r).is_empty(), "an encrypted track stays off");
}

#[test]
fn a_damaged_cluster_costs_only_itself() {
    let good = |t: u8| el(0x1F43B675, &[el(0xE7, &[t]), el(0xA3, &[0x81, 0, 0, 0x80, t])].concat());
    let bad = el(0x1F43B675, &[el(0xE7, &[1]), vec![0xA3, 0x88, 0x81]].concat());
    let mut file = webm(&[], &[el(0xE7, &[0]), el(0xA3, &[0x81, 0, 0, 0x80, 0])].concat());
    // the Segment has to be of unknown size for more clusters to follow
    let at = file.windows(4).position(|w| w == [0x18, 0x53, 0x80, 0x67]).unwrap() + 4;
    file.splice(at..at + if file[at] == 1 { 8 } else { 1 }, [0xFF]);
    file.extend([bad, good(2)].concat());
    assert_eq!(times(&packets(&mut open(&file)), 0), [0, 2]);
}

#[test]
fn files_of_other_kinds_are_refused() {
    let refused = |f: &[u8]| Reader::open(f).err();
    assert_eq!(refused(b""), Some(Error::Unsupported));
    assert_eq!(refused(b"RIFF\0\0\0\0AVI LIST"), Some(Error::Unsupported));
    assert_eq!(refused(&el(0x1A45DFA3, &el(0x4282, b"other"))), Some(Error::Unsupported));
    let end = PLAIN.windows(4).position(|w| w == b"moov").unwrap();
    assert_eq!(refused(&PLAIN[..end - 4]), Some(Error::Truncated), "a recording that was never finished");
}

// Damaged files ------------------------------------------------------------------------------------------------

/// xorshift: the same damage in every run.
struct Random(u64);

impl Random {
    fn below(&mut self, n: usize) -> usize {
        self.0 ^= self.0 << 13;
        self.0 ^= self.0 >> 7;
        self.0 ^= self.0 << 17;
        (self.0 % n as u64) as usize
    }
}

fn damage(file: &mut Vec<u8>, r: &mut Random) {
    for _ in 0..1 + r.below(6) {
        let at = r.below(file.len());
        match r.below(6) {
            0 => file[at] = r.below(256) as u8,
            1 => file[at] ^= 1 << r.below(8),
            2 => {
                let v = [0u32, 1, 0x7FFF_FFFF, 0x8000_0000, 0xFFFF_FFFF, 0xFFFF_FFF0][r.below(6)].to_be_bytes();
                for (d, s) in file[at..].iter_mut().zip(v) {
                    *d = s;
                }
            }
            3 => {
                let from = r.below(file.len());
                let n = r.below(64).min(file.len() - from.max(at));
                file.copy_within(from..from + n, at);
            }
            4 => {
                let n = r.below(16).min(file.len() - at);
                file.drain(at..at + n);
            }
            _ if r.below(4) == 0 => file.truncate(at.max(16)),
            _ => {}
        }
        if file.len() < 16 {
            return;
        }
    }
}

/// No damaged file may cause a panic, an endless loop, or packets that are not in the file. Set C3_FUZZ to a number
/// of rounds to run more than the usual few.
#[test]
fn damaged_files_do_no_harm() {
    let rounds = std::env::var("C3_FUZZ").ok().and_then(|v| v.parse().ok()).unwrap_or(4000);
    let mut r = Random(0x5EED_CA75);
    let mut p = Packet::default();
    for i in 0..rounds {
        let mut file = [PLAIN, FRAGMENTED, PCM, SONG, LIVE, INDEXED][i % 6].to_vec();
        damage(&mut file, &mut r);
        let copy = file.clone();
        let Ok(mut reader) = Reader::open(&copy[..]) else { continue };
        reader.mp4_tags();
        for round in 0..4 {
            for _ in 0..2000 {
                match reader.read(&mut p) {
                    Ok(true) => assert!(p.data.len() <= copy.len() + 256 && p.track < reader.tracks().len()),
                    _ => break,
                }
            }
            match round {
                0 => drop(reader.seek(r.below(3_000_000) as i64)),
                1 => drop(reader.measure_duration()),
                _ => drop(reader.seek(i64::MAX >> r.below(63))),
            }
        }
    }
}
