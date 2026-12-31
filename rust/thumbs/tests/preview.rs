//! Client and helper together, joined by buffers in place of the pipes, and the client against a helper that
//! answers nonsense.

use c3pixel::png_dec::{Packed, Unzip};
use thumbs::protocol::{Failure, Kind, Reply, Request, REPLY_LEN, REQUEST_LEN};
use thumbs::server::{serve, serve_media, Pipes};
use thumbs::{Client, Key, State};

struct Mem {
    input: Vec<u8>,
    at: usize,
    output: Vec<u8>,
}

impl Pipes for Mem {
    fn read(&mut self, buf: &mut [u8]) -> usize {
        // Small pieces, as a pipe gives them.
        let n = buf.len().min(self.input.len() - self.at).min(777);
        buf[..n].copy_from_slice(&self.input[self.at..self.at + n]);
        self.at += n;
        n
    }

    fn write(&mut self, data: &[u8]) -> bool {
        self.output.extend_from_slice(data);
        true
    }
}

struct Whole(Vec<u8>, usize);

impl Unzip for Whole {
    fn read(&mut self, out: &mut [u8]) -> Option<usize> {
        let n = out.len().min(self.0.len() - self.1);
        out[..n].copy_from_slice(&self.0[self.1..self.1 + n]);
        self.1 += n;
        Some(n)
    }
}

fn unzip<'a>(mut packed: Packed<'a>) -> Box<dyn Unzip + 'a> {
    let (mut data, mut buf) = (Vec::new(), [0; 4096]);
    loop {
        match packed.read(&mut buf) {
            0 => break,
            n => data.extend_from_slice(&buf[..n]),
        }
    }
    let data = miniz_oxide::inflate::decompress_to_vec_zlib_with_limit(&data, 1 << 28).unwrap_or_else(|e| e.output);
    Box::new(Whole(data, 0))
}

fn fixture(name: &str) -> Vec<u8> {
    std::fs::read(format!("{}/../c3pixel/tests/fixtures/pictures/{name}", env!("CARGO_MANIFEST_DIR"))).unwrap()
}

fn key(path: &str, max_side: u16) -> Key {
    Key { path: path.into(), size: 1, stamp: 0, max_side, kind: Kind::Picture }
}

fn run_helper(input: Vec<u8>) -> Vec<u8> {
    let mut pipes = Mem { input, at: 0, output: Vec::new() };
    serve(&mut pipes, unzip);
    pipes.output
}

/// Do everything the client asks for, with a working helper. Returns the paths in the order they were loaded.
fn drive(c: &mut Client, data: impl Fn(&str) -> Vec<u8>) -> Vec<String> {
    let mut order = Vec::new();
    while let Some(k) = c.next_load().cloned() {
        order.push(k.path.clone());
        assert!(order.len() < 100, "asks for the same things again");
        c.load(&data(&k.path), 0);
        let request = c.output().to_vec();
        c.wrote(request.len());
        for piece in run_helper(request).chunks(100) {
            assert!(!c.received(piece));
        }
    }
    order
}

#[test]
fn previews_of_every_kind_and_a_bad_file_fails_alone() {
    let names = ["rgb.png", "rgba.png", "turned.jpg", "broken.jpg", "palette.gif", "rgb.bmp", "notes.txt"];
    let mut c = Client::new(1 << 20);
    c.want(names.iter().map(|n| key(n, 8)));
    let order = drive(&mut c, |n| match n {
        "broken.jpg" => fixture("baseline-420.jpg")[..100].to_vec(),
        "notes.txt" => b"hello".to_vec(),
        n => fixture(n),
    });
    assert_eq!(order, names, "in the order wanted");
    let State::Ready { picture, original } = c.get(&key("rgb.png", 8)) else { panic!() };
    assert_eq!((picture.width(), picture.height(), original, picture.alpha), (8, 5, (19, 13), false));
    let State::Ready { picture, .. } = c.get(&key("rgba.png", 8)) else { panic!() };
    assert!(picture.alpha && picture.image.pixels().iter().any(|p| p >> 24 < 255));
    let State::Ready { picture, original } = c.get(&key("turned.jpg", 8)) else { panic!() };
    assert_eq!((picture.width(), picture.height(), original), (5, 8, (13, 19)));
    assert_eq!(c.get(&key("broken.jpg", 8)), State::Failed(Failure::Invalid));
    assert_eq!(c.get(&key("notes.txt", 8)), State::Failed(Failure::Unsupported));
    assert_eq!(c.get(&key("other", 8)), State::Waiting);
}

#[test]
fn a_small_picture_is_not_enlarged() {
    let mut c = Client::new(1 << 20);
    c.want([key("a", 256)]);
    drive(&mut c, |_| fixture("rgb.png"));
    let State::Ready { picture, .. } = c.get(&key("a", 256)) else { panic!() };
    assert_eq!((picture.width(), picture.height()), (19, 13));
}

#[test]
fn a_list_longer_than_the_cache_stops_and_follows_the_scroll() {
    // Room for four previews of 16 x 11.
    let mut c = Client::new(4 * 16 * 11 * 4 + 16 * 16 * 4);
    let keys: Vec<Key> = (0..50).map(|n| key(&format!("{n:02}"), 16)).collect();
    c.want(keys.clone());
    let first = drive(&mut c, |_| fixture("rgb.png"));
    assert!((4..=6).contains(&first.len()), "{first:?}");
    assert!(matches!(c.get(&keys[0]), State::Ready { .. }));
    c.want(keys[30..].to_vec());
    let second = drive(&mut c, |_| fixture("rgb.png"));
    assert_eq!(second[0], "30");
    assert!(matches!(c.get(&keys[30]), State::Ready { .. }));
    assert_eq!(c.get(&keys[0]), State::Waiting, "pushed out");
}

#[test]
fn what_is_no_longer_wanted_is_not_read() {
    let mut c = Client::new(1 << 20);
    c.want([key("a", 8), key("b", 8)]);
    assert_eq!(c.next_load().unwrap().path, "a");
    c.want([key("b", 8)]);
    assert_eq!(c.next_load().unwrap().path, "b");
    c.unreadable();
    assert_eq!(c.get(&key("b", 8)), State::Failed(Failure::Unreadable));
    assert_eq!(c.next_load(), None);
    c.clear();
    assert_eq!(c.next_load().unwrap().path, "b");
}

/// A client with one request sent.
fn sent() -> (Client, u32, Key) {
    let mut c = Client::new(1 << 20);
    let k = key("a", 4);
    c.want([k.clone()]);
    c.next_load();
    c.load(b"data", 1000);
    let head: [u8; REQUEST_LEN] = c.output()[..REQUEST_LEN].try_into().unwrap();
    c.wrote(c.output().len());
    (c, Request::decode(&head).unwrap().id, k)
}

#[test]
fn replies_that_do_not_fit_the_request_restart_the_helper() {
    let good = |id| {
        let original = (100, 100);
        Reply { id, status: 0, alpha: false, original, size: (4, 4), duration: -1, cover: 0, texts: [0; 3] }
    };
    let bad: [fn(Reply) -> Reply; 9] = [
        |r| Reply { id: r.id + 1, ..r },
        |r| Reply { size: (5, 1), ..r },
        |r| Reply { size: (0, 4), ..r },
        |r| Reply { original: (0, 4), ..r },
        |r| Reply { original: (1 << 30, 4), ..r },
        |r| Reply { status: 100, size: (0, 0), ..r },
        |r| Reply { texts: [1, 0, 0], ..r },
        |r| Reply { size: (0, 0), ..r },
        |r| Reply { status: 1, ..r },
    ];
    for change in bad {
        let (mut c, id, k) = sent();
        assert!(c.received(&change(good(id)).encode()));
        assert_eq!(c.get(&k), State::Failed(Failure::Helper));
    }
    let (mut c, id, _) = sent();
    let mut long = good(id).encode().to_vec();
    long.resize(REPLY_LEN + 4 * 4 * 4 + 1, 0);
    assert!(c.received(&long), "more pixels than announced");
    let (mut c, ..) = sent();
    assert!(c.received(&[b'x'; REPLY_LEN]));
}

#[test]
fn replies_nobody_asked_for_and_a_helper_that_hangs() {
    let mut c = Client::new(1 << 20);
    assert!(c.received(b"TR"));
    let (mut c, _, k) = sent();
    // The bytes written count as progress at the first tick.
    assert!(!c.tick(2000));
    assert!(!c.tick(6999));
    assert!(c.tick(7000));
    assert_eq!(c.get(&k), State::Failed(Failure::Helper));
    assert!(!c.tick(u64::MAX));
}

#[test]
fn the_helper_ends_on_nonsense() {
    assert!(run_helper(vec![0; 64]).is_empty());
    let huge = Request { id: 1, kind: Kind::Picture, max_side: 8, len: u64::MAX }.encode();
    assert!(run_helper(huge.to_vec()).is_empty());
    let cut = Request { id: 1, kind: Kind::Picture, max_side: 8, len: 100 }.encode();
    assert!(run_helper(cut.to_vec()).is_empty());
}

fn details_key(path: &str) -> Key {
    Key { kind: Kind::Details, ..key(path, 0) }
}

/// `photo` with an EXIF block that names maker and model.
fn with_camera(photo: &[u8]) -> Vec<u8> {
    let exif = c3pixel::exif::Exif {
        make: b"Cat Corp".to_vec(),
        model: b"CAT 2000".to_vec(),
        taken: b"2026:12:24 10:00:00".to_vec(),
        ..Default::default()
    };
    let mut out = photo.to_vec();
    exif.add_to_jpeg(&mut out);
    out
}

#[test]
fn details_of_a_picture() {
    let photo = with_camera(&fixture("baseline-444.jpg"));
    let mut c = Client::new(1 << 20);
    c.want([details_key("a.jpg"), details_key("b.png")]);
    drive(&mut c, |p| if p == "a.jpg" { photo.clone() } else { fixture("rgb.png") });
    let d = c.details(&details_key("a.jpg")).unwrap();
    assert!(d.width > 0 && d.height > 0);
    assert_eq!((d.camera.as_str(), d.taken.as_str()), ("CAT 2000", "24 Dec 2026 10:00"));
    assert_eq!((d.lens.as_str(), d.position.as_str()), ("", ""));
    assert_eq!(c.get(&details_key("a.jpg")), State::NoPicture);
    let d = c.details(&details_key("b.png")).unwrap();
    assert!(d.width > 0 && d.camera.is_empty() && d.taken.is_empty());
}

#[test]
fn details_of_a_damaged_file_fail() {
    let mut c = Client::new(1 << 20);
    c.want([details_key("a")]);
    drive(&mut c, |_| b"not a picture".to_vec());
    assert_eq!(c.get(&details_key("a")), State::Failed(Failure::Unsupported));
    assert!(c.details(&details_key("a")).is_none());
}

#[test]
fn a_media_helper_does_not_know_details() {
    let mut c = Client::new(1 << 20);
    c.want([details_key("a")]);
    c.next_load().unwrap();
    c.load(&[0; 10_000], 0);
    let request = c.output().to_vec();
    c.wrote(request.len());
    // Twice, so that the helper has to get past the file of the first.
    let mut pipes = Mem { input: request.repeat(2), at: 0, output: Vec::new() };
    serve_media(&mut pipes, |_, _| panic!("not a media request"));
    assert_eq!(pipes.output.len(), 2 * REPLY_LEN);
    assert!(!c.received(&pipes.output[..REPLY_LEN]));
    assert_eq!(c.get(&details_key("a")), State::Failed(Failure::Unsupported));
}

#[test]
fn details_that_make_no_sense_are_refused() {
    let long = "a".repeat(65) + "\n\n\n\n\n\n\n";
    for title in ["", "\n\n\n\n\n\n", "\n\n\n\n\n\n\n\n", "\x07\n\n\n\n\n\n\n", &long] {
        let mut c = Client::new(1 << 20);
        c.want([details_key("a")]);
        c.next_load().unwrap();
        c.load(b"x", 0);
        let request = c.output().to_vec();
        c.wrote(request.len());
        let id = Request::decode(request[..REQUEST_LEN].try_into().unwrap()).unwrap().id;
        let head = Reply {
            id,
            status: 0,
            alpha: false,
            original: (1, 1),
            size: (0, 0),
            duration: -1,
            cover: 0,
            texts: [title.len() as u16, 0, 0],
        };
        let mut bytes = head.encode().to_vec();
        bytes.extend_from_slice(title.as_bytes());
        assert!(c.received(&bytes), "{title:?}");
        assert_eq!(c.get(&details_key("a")), State::Failed(Failure::Helper));
    }
}

#[test]
fn the_exposure_line() {
    let mut d =
        thumbs::Details { exposure: "1/250 s".into(), aperture: "f/8".into(), iso: "160".into(), ..Default::default() };
    assert_eq!(d.exposure_line(), "1/250 s, f/8, ISO 160");
    d.aperture.clear();
    assert_eq!(d.exposure_line(), "1/250 s, ISO 160");
    assert_eq!(thumbs::Details::default().exposure_line(), "");
}
