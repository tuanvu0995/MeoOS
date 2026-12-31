//! Hostile and damaged archives.

mod common;
use archive::*;
use common::*;

fn no_leftovers(fs: &MemFs) {
    assert_eq!(fs.paths(), Vec::<&str>::new());
}

#[test]
fn safe_paths() {
    let ok = |raw: &str, want: &str| assert_eq!(safe_path(raw, 63).as_deref(), Ok(want), "{raw}");
    ok("a/b", "a/b");
    ok("./a//b/./c/", "a/b/c");
    ok("..a/b..", "..a/b..");
    ok("tiếng Việt", "tiếng Việt");
    let bad = |raw: &str, why| assert_eq!(safe_path(raw, 63), Err(why), "{raw}");
    for raw in ["/etc/passwd", "../a", "a/../../b", "a/..", "", ".", "./", "//a"] {
        bad(raw, Unsafe::Outside);
    }
    for raw in ["a\\b", "..\\a", "a\0b", "a\nb", "a\x7f", "a\u{85}"] {
        bad(raw, Unsafe::Character);
    }
    ok(&"x".repeat(63), &"x".repeat(63));
    bad(&"x".repeat(64), Unsafe::TooLong);
    bad(&"xxxxxxxxxxxxxxx/".repeat(65), Unsafe::TooLong);
    ok(&vec!["d"; MAX_DEPTH].join("/"), &vec!["d"; MAX_DEPTH].join("/"));
    bad(&vec!["d"; MAX_DEPTH + 1].join("/"), Unsafe::TooLong);
}

#[test]
fn numbered_names() {
    assert_eq!(numbered("a.txt", 2, false, 63), "a 2.txt");
    assert_eq!(numbered("src.tar.gz", 3, false, 63), "src 3.tar.gz");
    assert_eq!(numbered(".profile", 2, false, 63), ".profile 2");
    assert_eq!(numbered("v1.2", 2, true, 63), "v1.2 2");
    assert_eq!(numbered(&format!("{}.txt", "é".repeat(29)), 10, false, 62), format!("{} 10.txt", "é".repeat(27)));
    assert_eq!(archive_stem("A.TAR.GZ"), Some("A"));
    assert_eq!(archive_stem(".zip"), None);
    assert_eq!(archive_stem("é.txt"), None);
}

#[test]
fn names_that_escape_are_skipped() {
    for format in [Format::Zip, Format::Tar, Format::TarGz] {
        let items: [(&str, &[u8]); 7] = [
            ("ok/file", b"good"),
            ("../evil", b"x"),
            ("ok/../../evil", b"x"),
            ("/etc/passwd", b"x"),
            ("ok\\..\\evil", b"x"),
            ("ok/file", b"twice"),
            ("ok/file/below", b"x"),
        ];
        let mut fs = fs();
        let data = make(format, &items);
        let job = extract(&mut fs, &data, "a", ExtractOptions::default()).unwrap();
        assert_eq!(job.skipped_count(), 6);
        assert_eq!(fs.paths(), ["/d/ok", "/d/ok/file"]);
        assert_eq!(fs.data("/d/ok/file").unwrap(), b"good");
    }
}

/// Changes the type of a tar entry and corrects the checksum.
fn retype(tar: &mut [u8], at: usize, kind: u8, link: &[u8]) {
    let h = &mut tar[at..at + 512];
    h[156] = kind;
    h[157..157 + link.len()].copy_from_slice(link);
    h[148..156].fill(b' ');
    let sum: u32 = h.iter().map(|&b| b as u32).sum();
    h[148..156].copy_from_slice(format!("{sum:06o}\0 ").as_bytes());
}

#[test]
fn links_and_devices_are_never_created() {
    for kind in *b"12346S" {
        // first a link called "ok" to somewhere else, then a file "through" it
        let mut tar = make(Format::Tar, &[("ok", b""), ("ok/evil", b"data")]);
        retype(&mut tar, 0, kind, b"/etc");
        let mut fs = fs();
        let job = extract(&mut fs, &tar, "a.tar", ExtractOptions::default()).unwrap();
        assert_eq!(job.skipped(), [("ok".into(), Unsafe::Special)]);
        assert!(matches!(fs.nodes["/d/ok"], Node::Dir));
    }
}

#[test]
fn a_link_in_the_destination_is_not_followed() {
    let mut fs = fs();
    fs.nodes.insert("/d/out".into(), Node::Link);
    let options = ExtractOptions { place: Place::Merge { overwrite: true }, ..Default::default() };
    let tar = make(Format::Tar, &[("out/evil", b"x"), ("out/sub/evil", b"x"), ("fine", b"x")]);
    let job = extract(&mut fs, &tar, "a.tar", options).unwrap();
    assert_eq!(job.skipped_count(), 2);
    assert_eq!(fs.paths(), ["/d/fine", "/d/out"]);
}

#[test]
fn bombs() {
    let zeros = vec![0; 20_000_000];
    for format in [Format::Zip, Format::TarGz] {
        let data = make(format, &[("a", b"1"), ("zeros", &zeros)]);
        assert!(data.len() < 100_000);
        let mut fs = fs();
        let options = ExtractOptions { max_bytes: 1_000_000, ..Default::default() };
        assert_eq!(extract(&mut fs, &data, "a", options).err(), Some(Error::NoSpace));
        no_leftovers(&fs);
    }
    // a .gz does not tell its size: stopped on the way
    let (mut w, mut data) = (GzipWriter::new(0), Vec::new());
    w.write(&zeros, &mut data).unwrap();
    w.finish(&mut data).unwrap();
    let mut fs = fs();
    let options = ExtractOptions { max_bytes: 1_000_000, ..Default::default() };
    assert_eq!(extract(&mut fs, &data, "a.gz", options).err(), Some(Error::NoSpace));
    no_leftovers(&fs);
}

#[test]
fn too_many_entries() {
    let deep = "d/".repeat(90);
    for items in [vec![("a", &b""[..]); 1], vec![(deep.as_str(), &b""[..])]] {
        let data = make(Format::Zip, &items);
        let mut fs = fs();
        let options = ExtractOptions { max_entries: 0, ..Default::default() };
        assert_eq!(extract(&mut fs, &data, "a", options).err(), Some(Error::TooMany("entries")));
        no_leftovers(&fs);
    }
}

fn find(data: &[u8], what: &[u8]) -> Vec<usize> {
    (0..data.len() - what.len()).filter(|&i| data[i..].starts_with(what)).collect()
}

#[test]
fn zip_entries_that_share_data() {
    let mut zip = make(Format::Zip, &[("a", &Random(1).bytes(5000)), ("b", b"")]);
    let central = find(&zip, b"PK\x01\x02");
    // "b" claims the data of "a" again
    let (a, b) = (central[0], central[1]);
    let sizes = zip[a + 16..a + 28].to_vec();
    zip[b + 16..b + 28].copy_from_slice(&sizes);
    zip[b + 42..b + 46].fill(0);
    let mut fs = fs();
    assert_eq!(
        extract(&mut fs, &zip, "a.zip", ExtractOptions::default()).err(),
        Some(Error::Damaged("zip entries overlap"))
    );
    no_leftovers(&fs);
}

#[test]
fn zip_that_lies_or_needs_more() {
    let good = make(Format::Zip, &[("a", &b"hello world ".repeat(100))]);
    let c = find(&good, b"PK\x01\x02")[0];
    let run = |at: usize, value: &[u8]| {
        let mut zip = good.clone();
        zip[at..at + value.len()].copy_from_slice(value);
        let mut fs = fs();
        let result = extract(&mut fs, &zip, "a.zip", ExtractOptions::default()).err();
        no_leftovers(&fs);
        result
    };
    assert_eq!(run(c + 8, &[1]), Some(Error::Encrypted));
    assert_eq!(run(c + 10, &[99]), Some(Error::Unsupported("zip compression method")));
    assert_eq!(run(c + 16, &[0, 0, 0, 0]), Some(Error::Damaged("zip entry checksum")));
    assert_eq!(run(c + 24, &[1, 0]), Some(Error::Damaged("zip entry checksum")));
    assert_eq!(run(c + 24, &[0xFF, 0xFF]), Some(Error::Damaged("zip entry checksum")));
    assert_eq!(run(c + 20, &[5, 0]), Some(Error::Damaged("compressed data ends too early")));
    assert_eq!(run(c + 42, &[1]), Some(Error::Damaged("zip entry header")));
    assert_eq!(run(c, &[0]), Some(Error::Damaged("zip directory entry")));
    assert_eq!(run(good.len() - 18, &[1]), Some(Error::Unsupported("zip in several parts")));
}

/// Every archive cut short anywhere must give an error or a clean subset, never a wrong file.
#[test]
fn cut_short() {
    let items: [(&str, &[u8]); 3] = [("a", b"first file"), ("d/", b""), ("d/b", &[7; 700])];
    for format in [Format::Zip, Format::Tar, Format::TarGz] {
        let data = make(format, &items);
        for len in 0..data.len() {
            let mut fs = fs();
            match extract(&mut fs, &data[..len], "a", ExtractOptions::default()) {
                Err(_) => no_leftovers(&fs),
                // tar has no overall checksum: cut between two entries it is just a shorter archive
                Ok(_) => {
                    assert_eq!(format, Format::Tar, "at {len}");
                    for (path, node) in &fs.nodes {
                        if let Node::File { data, .. } = node {
                            assert!(items.iter().any(|(n, d)| path.ends_with(n) && *d == &data.borrow()[..]));
                        }
                    }
                }
            }
        }
    }
}

/// Random damage. Must not panic, hang, write outside the destination (the test file system checks every path) or
/// leave anything after an error. ARCHIVE_FUZZ sets the number of rounds, ARCHIVE_SEED the start.
#[test]
fn random_damage() {
    let env = |name, default| std::env::var(name).ok().and_then(|v| v.parse().ok()).unwrap_or(default);
    let (rounds, mut random) = (env("ARCHIVE_FUZZ", 20_000), Random(env("ARCHIVE_SEED", 1)));
    let long = "n".repeat(200);
    let noise = Random(2).bytes(3000);
    let items: [(&str, &[u8]); 5] =
        [("a", b"text text text text text"), ("d/", b""), ("d/noise", &noise), (&long, b"x"), ("d/z", &[0; 9000])];
    let mut gz = Vec::new();
    let mut w = GzipWriter::new(0);
    w.write(&noise, &mut gz).unwrap();
    w.finish(&mut gz).unwrap();
    let seeds = [make(Format::Zip, &items), make(Format::Tar, &items), make(Format::TarGz, &items), gz];
    let merge = Place::Merge { overwrite: true };
    for round in 0..rounds {
        let mut data = seeds[round as usize % seeds.len()].clone();
        for _ in 0..1 + random.below(4) {
            let at = random.below(data.len());
            match random.below(6) {
                0 => data[at] = random.next() as u8,
                1 => data[at] ^= 1 << random.below(8),
                2 => data[at] = [0, 0xFF, b'/', b'.'][random.below(4)],
                3 => data.truncate(at + 1),
                4 => {
                    // copy a piece somewhere else
                    let n = random.below(64).min(data.len() - at);
                    let piece = data[at..at + n].to_vec();
                    let to = random.below(data.len() - n + 1);
                    data[to..to + n].copy_from_slice(&piece);
                }
                _ => {
                    let n = random.below(8).min(data.len() - at);
                    data[at..at + n].fill([0, 0xFF][random.below(2)]);
                }
            }
        }
        // a wrong checksum would end most tar tests at the header: correct it
        if round % 8 == 1 {
            for at in (0..data.len() / 512).map(|i| i * 512) {
                if data[at] != 0 && data[at + 257..].starts_with(b"ustar") {
                    let kind = data[at + 156];
                    retype(&mut data, at, kind, b"");
                }
            }
        }
        let place = if round % 3 == 0 { merge } else { Place::Tidy };
        let options = ExtractOptions { place, max_bytes: 100_000, ..Default::default() };
        let mut fs = fs();
        if extract(&mut fs, &data, "a", options).is_err() && place == Place::Tidy {
            no_leftovers(&fs);
        }
        assert!(!fs.paths().iter().any(|p| p.contains(".extract")), "round {round}");
    }
}

#[test]
fn a_double_click_drops_apple_double_files() {
    let apple: &[u8] = b"\x00\x05\x16\x07\x00\x02 attributes";
    let items: [(&str, &[u8]); 5] =
        [("._src", apple), ("src/", b""), ("src/._a", apple), ("src/a", b"data"), ("src/._b", b"no Mac data")];
    let data = make(Format::TarGz, &items);
    let mut tidy = fs();
    let job = extract(&mut tidy, &data, "a.tar.gz", ExtractOptions::default()).unwrap();
    assert_eq!((job.result(), job.skipped_count()), (Some("/d/src"), 0));
    assert_eq!(tidy.paths(), ["/d/src", "/d/src/._b", "/d/src/a"]);
    assert_eq!(tidy.data("/d/src/._b").unwrap(), b"no Mac data");
    // a command keeps everything, as tar does on Linux
    let mut merged = fs();
    let options = ExtractOptions { place: Place::Merge { overwrite: true }, ..Default::default() };
    extract(&mut merged, &data, "a.tar.gz", options).unwrap();
    assert_eq!(merged.data("/d/src/._a").unwrap(), apple);
    assert_eq!(merged.data("/d/._src").unwrap(), apple);
}

#[test]
fn only_the_chosen_items_of_a_folder() {
    let items: [(&str, &[u8]); 6] =
        [("top/a", b"a"), ("top/b", b"b"), ("top/sub/c", b"c"), ("topper", b"x"), ("../out", b"x"), ("other", b"x")];
    let data = make(Format::Zip, &items);
    let options = ExtractOptions { within: "top".into(), only: vec!["a".into(), "sub".into()], ..Default::default() };
    let mut fs = fs();
    let job = extract(&mut fs, &data, "a.zip", options).unwrap();
    assert_eq!((job.result(), job.skipped_count()), (Some("/d/a"), 0));
    assert_eq!(fs.paths(), ["/d/a", "/d/a/a", "/d/a/sub", "/d/a/sub/c"]);
}
