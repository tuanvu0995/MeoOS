//! `Decoder` on its own, fed as a reader of video files would do it. The packets come from the audio files of the
//! tests; the result must be what `AudioFile` gives.
mod common;

use audiodec::{Codec, Decoder, Error};
use common::*;

/// Packets of an Ogg file with one stream.
fn ogg_packets(data: &[u8]) -> Vec<Vec<u8>> {
    let (mut pos, mut packets, mut part) = (0, Vec::new(), Vec::new());
    while pos < data.len() {
        let segments = data[pos + 26] as usize;
        let mut body = pos + 27 + segments;
        for i in 0..segments {
            let n = data[pos + 27 + i] as usize;
            part.extend_from_slice(&data[body..body + n]);
            body += n;
            if n < 255 {
                packets.push(std::mem::take(&mut part));
            }
        }
        pos = body;
    }
    packets
}

fn xiph_lacing(headers: &[Vec<u8>]) -> Vec<u8> {
    let mut out = vec![headers.len() as u8 - 1];
    for h in &headers[..headers.len() - 1] {
        out.extend(std::iter::repeat_n(255, h.len() / 255));
        out.push((h.len() % 255) as u8);
    }
    out.extend(headers.concat());
    out
}

fn decode(decoder: &mut Decoder, packets: &[Vec<u8>]) -> Vec<i16> {
    let mut out = Vec::new();
    for p in packets {
        decoder.decode(p, &mut out).unwrap();
    }
    out
}

fn adts_payloads(data: &[u8]) -> Vec<Vec<u8>> {
    let (mut pos, mut frames) = (0, Vec::new());
    while pos < data.len() {
        let h = &data[pos..];
        let len = (h[3] as usize & 3) << 11 | (h[4] as usize) << 3 | h[5] as usize >> 5;
        frames.push(h[7..len].to_vec());
        pos += len;
    }
    frames
}

#[test]
fn vorbis() {
    let packets = ogg_packets(&fixture("tone.ogg"));
    let config = xiph_lacing(&packets[..3]);
    let mut decoder = Decoder::open(Codec::Vorbis, &config, 0, 0).unwrap();
    assert_eq!((decoder.rate(), decoder.channels()), (44_100, 2));
    let expected = decode_all(&mut open("tone.ogg"));
    assert_eq!(decode(&mut decoder, &packets[3..])[..expected.len()], expected);
    for cut in 0..200 {
        assert!(Decoder::open(Codec::Vorbis, &config[..cut], 44_100, 2).is_err());
    }
}

#[test]
fn opus() {
    let packets = ogg_packets(&fixture("tone.opus"));
    let mut decoder = Decoder::open(Codec::Opus, &packets[0], 0, 0).unwrap();
    assert_eq!((decoder.rate(), decoder.delay()), (48_000, 312));
    let expected = decode_all(&mut open("tone.opus"));
    assert_eq!(
        decode(&mut decoder, &packets[2..])[312 * 2..][..expected.len()],
        expected
    );
}

#[test]
fn flac_config_with_and_without_signature() {
    let data = fixture("tone.flac");
    let bare = Decoder::open(Codec::Flac, &data[8..42], 0, 0).unwrap();
    let whole = Decoder::open(Codec::Flac, &data[..100], 0, 0).unwrap();
    assert_eq!((bare.rate(), whole.rate()), (44_100, 44_100));
    assert_eq!(
        Decoder::open(Codec::Flac, &data[8..41], 0, 0).err(),
        Some(Error::Damaged)
    );
}

#[test]
fn an_error_does_not_end_the_stream() {
    let mut packets = ogg_packets(&fixture("tone.opus"));
    let mut decoder = Decoder::open(Codec::Opus, &packets[0], 0, 0).unwrap();
    let mut out = Vec::new();
    assert_eq!(decoder.decode(&[], &mut out), Err(Error::Damaged));
    decoder.flush();
    assert_eq!(decoder.decode(&packets.swap_remove(5), &mut out), Ok(960));
    assert_eq!(
        Decoder::open(Codec::Pcm, &[], 44_100, 2).err(),
        Some(Error::Unsupported)
    );
}
