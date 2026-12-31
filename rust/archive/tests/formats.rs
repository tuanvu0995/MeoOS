//! Writing and reading back every format, and the two jobs on well-formed archives.

mod common;
use archive::*;
use common::*;

const FORMATS: [(Format, &str); 3] = [(Format::Zip, "a.zip"), (Format::Tar, "a.tar"), (Format::TarGz, "a.tar.gz")];

fn sample() -> Vec<(String, Vec<u8>)> {
    let long = format!("{}/{}.txt", "folder-name".repeat(12), "x".repeat(120));
    let deep = format!("{}file", "abcdefghi/".repeat(20));
    vec![
        ("empty".into(), vec![]),
        ("dir/".into(), vec![]),
        ("dir/text.txt".into(), b"hello hello hello".repeat(9000)),
        ("dir/noise".into(), Random(7).bytes(100_000)),
        ("dir/block".into(), vec![1; 512]),
        ("tên tiếng Việt.txt".into(), b"xin ch\xc3\xa0o".to_vec()),
        (long, b"long name".to_vec()),
        (deep, b"fits the ustar prefix".to_vec()),
    ]
}

fn borrowed(items: &[(String, Vec<u8>)]) -> Vec<(&str, &[u8])> {
    items.iter().map(|(n, d)| (n.as_str(), d.as_slice())).collect()
}

#[test]
fn round_trip() {
    let items = sample();
    for (format, name) in FORMATS {
        let got = list(&make(format, &borrowed(&items)), name).unwrap();
        assert_eq!(got.len(), items.len());
        for ((e, data), (want_name, want)) in got.iter().zip(&items) {
            assert_eq!((&e.name, data), (want_name, want), "{format:?}");
            assert_eq!(e.kind, if want_name.ends_with('/') { Kind::Dir } else { Kind::File });
            assert_eq!(e.size, Some(want.len() as u64));
            assert_eq!(e.mtime, Some(1_700_000_001));
        }
    }
}

#[test]
fn skipping_reads_nothing_wrong() {
    let items = sample();
    for (format, name) in FORMATS {
        let data = make(format, &borrowed(&items));
        let mut r = Reader::open(Box::new(&data[..]), name).unwrap();
        for (i, (want_name, want)) in items.iter().enumerate() {
            assert_eq!(&r.next_entry().unwrap().unwrap().name, want_name);
            match i % 3 {
                0 => assert_eq!(&read_all(&mut r).unwrap(), want),
                1 => assert_eq!(r.read(&mut [0; 10]).unwrap(), want.len().min(10)),
                _ => {}
            }
        }
        assert_eq!(r.next_entry().unwrap(), None);
        assert_eq!(r.next_entry().unwrap(), None);
    }
}

#[test]
fn streams() {
    let items = sample();
    for (format, name) in &FORMATS[1..] {
        let mut r = Reader::open(Box::new(Pipe(make(*format, &borrowed(&items)), 0)), name).unwrap();
        for (i, (want_name, want)) in items.iter().enumerate() {
            assert_eq!(&r.next_entry().unwrap().unwrap().name, want_name);
            if i % 2 == 0 {
                assert_eq!(&read_all(&mut r).unwrap(), want);
            }
        }
        assert_eq!(r.next_entry().unwrap(), None);
    }
    let zip = make(Format::Zip, &[("a", b"a")]);
    assert_eq!(Reader::open(Box::new(Pipe(zip, 0)), "a.zip").err(), Some(Error::Unsupported("zip from a stream")));
    assert_eq!(Reader::open(Box::new(Pipe(vec![7; 2000], 0)), "a").err(), Some(Error::NotArchive));
}

#[test]
fn plain_gzip() {
    for want in [vec![], b"short".to_vec(), Random(3).bytes(70_000)] {
        let mut w = GzipWriter::new(0);
        let mut data = Vec::new();
        w.write(&want, &mut data).unwrap();
        w.finish(&mut data).unwrap();
        // a second member and zero padding belong to the same file
        let mut twice = data.repeat(2);
        twice.extend([0; 100]);
        for (data, want) in [(data, want.clone()), (twice, want.repeat(2))] {
            let got = list(&data, "notes.txt.gz").unwrap();
            assert_eq!(got.len(), 1);
            assert_eq!((got[0].0.name.as_str(), got[0].0.size), ("notes.txt", None));
            assert_eq!(got[0].1, want);
        }
    }
}

/// Made by Python: zlib.compress(b"hello zlib " * 10, 6)
const ZLIB: [u8; 22] =
    [120, 156, 203, 72, 205, 201, 201, 87, 168, 202, 201, 76, 82, 200, 160, 61, 19, 0, 198, 49, 40, 51];

fn unzlib(data: Vec<u8>) -> Result<Vec<u8>> {
    let (mut r, mut out, mut buf) = (ZlibReader::new(Box::new(Pipe(data, 0))), Vec::new(), [0; 7]);
    loop {
        match r.read(&mut buf)? {
            0 => return Ok(out),
            n => out.extend_from_slice(&buf[..n]),
        }
    }
}

#[test]
fn zlib_streams() {
    let want = b"hello zlib ".repeat(10);
    assert_eq!(unzlib(ZLIB.to_vec()).unwrap(), want);
    assert_eq!(unzlib([&ZLIB[..], b"more"].concat()).unwrap(), want);
    for len in 0..ZLIB.len() {
        assert!(unzlib(ZLIB[..len].to_vec()).is_err(), "{len}");
    }
    let mut bad = ZLIB.to_vec();
    *bad.last_mut().unwrap() ^= 1;
    assert_eq!(unzlib(bad), Err(Error::Damaged("zlib checksum")));
    assert!(unzlib(vec![0; 50]).is_err());
}

#[test]
fn empty_archives() {
    for (format, name) in FORMATS {
        assert_eq!(list(&make(format, &[]), name).unwrap(), []);
    }
}

#[test]
fn not_archives() {
    for data in [vec![], b"hello".to_vec(), vec![b'x'; 5000], Random(5).bytes(70_000)] {
        assert_eq!(list(&data, "a.zip").err(), Some(Error::NotArchive));
    }
}

#[test]
fn zip_behind_a_program() {
    let mut data = b"MZ program".repeat(100);
    data.extend(make(Format::Zip, &[("a", b"one"), ("b", b"two")]));
    data.truncate(data.len() - 2);
    data.extend(b"\x07\0comment");
    let got = list(&data, "setup.exe").unwrap();
    assert_eq!((got[0].1.as_slice(), got[1].1.as_slice()), (&b"one"[..], &b"two"[..]));
}

#[test]
fn zip_with_more_than_65535_entries() {
    let names: Vec<String> = (0..70_000).map(|i| format!("f{i}/")).collect();
    let items: Vec<(&str, &[u8])> = names.iter().map(|n| (n.as_str(), &b""[..])).collect();
    let data = make(Format::Zip, &items);
    let mut r = Reader::open(Box::new(&data[..]), "a.zip").unwrap();
    assert_eq!(r.entries(), Some(70_000));
    let mut n = 0;
    while let Some(e) = r.next_entry().unwrap() {
        assert_eq!(e.name, names[n]);
        n += 1;
    }
    assert_eq!(n, 70_000);
}

/// A sink that keeps only what is not part of a long run of one byte, and a source that plays it back: a file of
/// several GB without the memory for it.
#[derive(Default)]
struct Sparse {
    parts: Vec<(u64, Vec<u8>)>,
    len: u64,
}

impl Sink for Sparse {
    fn write_all(&mut self, data: &[u8]) -> Result<()> {
        if data.iter().any(|&b| b != 0) {
            self.parts.push((self.len, data.to_vec()));
        }
        self.len += data.len() as u64;
        Ok(())
    }
}

impl Source for &Sparse {
    fn read_at(&mut self, pos: u64, buf: &mut [u8]) -> Result<usize> {
        let n = (buf.len() as u64).min(self.len - pos) as usize;
        buf[..n].fill(0);
        let first = self.parts.partition_point(|(at, d)| at + d.len() as u64 <= pos);
        for (at, d) in self.parts[first..].iter().take_while(|(at, _)| *at < pos + n as u64) {
            for (i, &b) in d.iter().enumerate() {
                if let Some(slot) = (at + i as u64).checked_sub(pos).filter(|&s| s < n as u64) {
                    buf[slot as usize] = b;
                }
            }
        }
        Ok(n)
    }
    fn size(&self) -> Option<u64> {
        Some(self.len)
    }
}

#[test]
fn tar_with_a_file_over_8_gb() {
    let size = (9u64 << 30) + 5;
    let mut file = Sparse::default();
    let mut w = Writer::new(Format::Tar);
    w.begin(&Entry { size: Some(size), ..entry("big", Kind::File, 0) }, &mut file).unwrap();
    file.len += size; // a hole in place of the data
    w.end(&mut file).unwrap();
    w.begin(&entry("after", Kind::File, 2), &mut file).unwrap();
    w.data(b"ok", &mut file).unwrap();
    w.end(&mut file).unwrap();
    // the end of the archive is not needed: a missing end mark is accepted
    let mut r = Reader::open(Box::new(&file), "a.tar").unwrap();
    assert_eq!(r.next_entry().unwrap().unwrap().size, Some(size));
    assert_eq!(r.next_entry().unwrap().unwrap().name, "after");
    assert_eq!(read_all(&mut r).unwrap(), b"ok");
}

#[test]
fn extract_one_item_as_it_is() {
    for (format, name) in FORMATS {
        let data = make(format, &[("top/a", b"1"), ("top/sub/b", b"2"), ("./top/sub/c", b"3")]);
        let mut fs = fs();
        for want in ["/d/top", "/d/top 2", "/d/top 3"] {
            let job = extract(&mut fs, &data, name, ExtractOptions::default()).unwrap();
            assert_eq!(job.result(), Some(want));
            assert_eq!(job.progress().percent(), Some(100));
            assert_eq!(fs.data(&format!("{want}/sub/c")).unwrap(), b"3");
        }
        assert!(!fs.paths().iter().any(|p| p.contains(".extract")));
    }
}

#[test]
fn extract_many_items_into_a_folder() {
    let data = make(Format::Zip, &[("a", b"1"), ("b", b"2"), ("__MACOSX/._a", b"x")]);
    let mut fs = fs();
    let job = extract(&mut fs, &data, "My files.v1.zip", ExtractOptions::default()).unwrap();
    assert_eq!((job.result(), job.skipped_count()), (Some("/d/My files.v1"), 0));
    let job = extract(&mut fs, &data, "My files.v1.zip", ExtractOptions::default()).unwrap();
    assert_eq!(job.result(), Some("/d/My files.v1 2"));
    assert_eq!(fs.paths().len(), 6);
}

#[test]
fn extract_merges_for_commands() {
    let mut fs = fs();
    fs.nodes.insert("/d/src".into(), Node::Dir);
    fs.put("/d/src/keep", b"mine");
    fs.put("/d/src/a", b"old");
    let data = make(Format::Tar, &[("./", b""), ("src/a", b"new"), ("src/b", b"b"), ("src/keep/x", b"no")]);
    let options = |overwrite| ExtractOptions { place: Place::Merge { overwrite }, ..Default::default() };
    let job = extract(&mut fs, &data, "a.tar", options(false)).unwrap();
    let skipped = [("src/a".into(), Unsafe::Duplicate), ("src/keep/x".into(), Unsafe::Duplicate)];
    assert_eq!(job.skipped(), skipped);
    assert_eq!((fs.data("/d/src/a").unwrap(), fs.data("/d/src/b").unwrap()), (b"old".to_vec(), b"b".to_vec()));
    extract(&mut fs, &data, "a.tar", options(true)).unwrap();
    assert_eq!((fs.data("/d/src/a").unwrap(), fs.data("/d/src/keep").unwrap()), (b"new".to_vec(), b"mine".to_vec()));
    assert_eq!(fs.paths(), ["/d/src", "/d/src/a", "/d/src/b", "/d/src/keep"]);
}

fn compress(fs: &mut MemFs, names: &[&str], name: &str, format: Format) -> Result<Compress<MemFs>> {
    let names: Vec<String> = names.iter().map(|n| n.to_string()).collect();
    let mut job = Compress::new("/d", &names, name, CompressOptions { format, tag: 1, max_name: 63 });
    let mut last = 0;
    while !job.step(fs)? {
        assert!(job.progress().bytes >= last);
        last = job.progress().bytes;
    }
    assert_eq!(job.progress().percent(), Some(100));
    Ok(job)
}

#[test]
fn compress_then_extract() {
    for (format, name) in FORMATS {
        let mut fs = fs();
        for dir in ["/d/p", "/d/p/sub", "/d/p/empty"] {
            fs.nodes.insert(dir.into(), Node::Dir);
        }
        fs.nodes.insert("/d/p/link".into(), Node::Link);
        fs.put("/d/p/sub/big", &Random(9).bytes(200_000));
        fs.put("/d/p/none", b"");
        if let Some(Node::File { executable, .. }) = fs.nodes.get_mut("/d/p/none") {
            *executable = true;
        }
        let job = compress(&mut fs, &["p"], name, format).unwrap();
        assert_eq!((job.result().unwrap(), job.left_out()), (format!("/d/{name}").as_str(), 1));
        assert_eq!(job.progress().entries, 5);
        let data = fs.data(&format!("/d/{name}")).unwrap();
        extract(&mut fs, &data, name, ExtractOptions::default()).unwrap();
        assert_eq!(fs.data("/d/p 2/sub/big"), fs.data("/d/p/sub/big"));
        assert!(matches!(fs.nodes["/d/p 2/none"], Node::File { executable: true, .. }));
        assert!(matches!(fs.nodes["/d/p 2/empty"], Node::Dir));
        let again = compress(&mut fs, &["p"], name, format).unwrap();
        assert_eq!(again.result().unwrap(), format!("/d/{}", name.replacen('.', " 2.", 1)));
        assert!(!fs.paths().iter().any(|p| p.contains(".compress")));
    }
}

#[test]
fn failed_or_cancelled_compression_leaves_nothing() {
    let mut fs = fs();
    fs.put("/d/f", &Random(1).bytes(300_000));
    fs.room = Some(100_000);
    assert_eq!(compress(&mut fs, &["f"], "f.zip", Format::Zip).err(), Some(Error::Io(-28)));
    assert_eq!(fs.paths(), ["/d/f"]);
    fs.room = None;
    assert_eq!(compress(&mut fs, &["gone"], "f.zip", Format::Zip).err(), Some(Error::Changed));
    let mut job =
        Compress::new("/d", &["f".into()], "f.zip", CompressOptions { format: Format::Zip, tag: 1, max_name: 63 });
    for _ in 0..8 {
        assert!(!job.step(&mut fs).unwrap());
    }
    assert_eq!(fs.paths().len(), 2);
    job.cancel(&mut fs).unwrap();
    assert_eq!((job.step(&mut fs), job.result()), (Ok(true), None));
    assert_eq!(fs.paths(), ["/d/f"]);
}

/// Every path with the bytes of the files.
fn snapshot(fs: &MemFs) -> Vec<(String, Option<Vec<u8>>)> {
    fs.paths().iter().map(|p| (p.to_string(), fs.data(p))).collect()
}

/// Cancels after 0, 1, 2, ... steps until the job is done first. The destination already holds a folder and files
/// with the names the archive uses.
#[test]
fn cancel_at_any_step_keeps_what_was_there() {
    let big = Random(3).bytes(200_000);
    let items: [(&str, &[u8]); 4] = [("top/a", &big), ("top/new/b", &big), ("top/new/", b""), ("other", b"new")];
    let data = make(Format::Zip, &items);
    let places = [Place::Tidy, Place::Merge { overwrite: false }, Place::Merge { overwrite: true }];
    for place in places {
        for steps in 0.. {
            let mut fs = fs();
            fs.nodes.insert("/d/top".into(), Node::Dir);
            fs.put("/d/top/a", b"mine");
            fs.put("/d/top/keep", b"mine");
            fs.put("/d/other", b"mine");
            let before = snapshot(&fs);
            let options = ExtractOptions { place, tag: 1, ..Default::default() };
            let reader = Reader::open(Box::new(data.as_slice()), "top.zip").unwrap();
            let mut job = Extract::new(reader, "/d", "top.zip", options);
            let finished = (0..steps).any(|_| job.step(&mut fs).unwrap());
            if finished {
                assert!(steps > 8, "too few steps to have cancelled in the middle of a file");
                break;
            }
            job.cancel(&mut fs).unwrap();
            assert_eq!((job.step(&mut fs), job.result()), (Ok(true), None));
            let after = snapshot(&fs);
            match place {
                // nothing of the extraction is left, and nothing else has changed
                Place::Tidy => assert_eq!(after, before, "after {steps} steps"),
                // files that were complete stay; the unfinished one and every hidden name are gone
                Place::Merge { overwrite } => {
                    for (path, data) in &before {
                        let replaced = overwrite && path != "/d/top/keep" && fs.data(path).as_ref() != data.as_ref();
                        let now = after.iter().find(|(p, _)| p == path).map(|(_, d)| d);
                        match path.as_str() {
                            "/d/top/a" if replaced => assert_eq!(now, Some(&Some(big.clone()))),
                            "/d/other" if replaced => assert_eq!(now, Some(&Some(b"new".to_vec()))),
                            _ => assert_eq!(now, Some(data), "{path} after {steps} steps"),
                        }
                    }
                    assert!(!fs.paths().iter().any(|p| p.contains(".extract")), "after {steps} steps");
                    let unfinished = fs.data("/d/top/new/b").is_some_and(|d| d != big);
                    assert!(!unfinished, "a part of a file after {steps} steps");
                }
            }
        }
    }
}

/// The jobs must not need much stack, whatever thread they run on. Unoptimised code does: `--release` only.
#[test]
#[cfg_attr(debug_assertions, ignore)]
fn small_stack() {
    let run = || {
        for (format, name) in FORMATS {
            let mut fs = fs();
            fs.put("/d/f", &Random(1).bytes(100_000));
            compress(&mut fs, &["f"], name, format).unwrap();
            let data = fs.data(&format!("/d/{name}")).unwrap();
            extract(&mut fs, &data, name, ExtractOptions::default()).unwrap();
        }
    };
    std::thread::Builder::new().stack_size(32 * 1024).spawn(run).unwrap().join().unwrap();
}

/// A sink whose bytes can still be read after the job took it.
#[derive(Clone, Default)]
struct Shared(std::rc::Rc<std::cell::RefCell<Vec<u8>>>);

impl Sink for Shared {
    fn write_all(&mut self, data: &[u8]) -> Result<()> {
        self.0.borrow_mut().extend_from_slice(data);
        Ok(())
    }
}

#[test]
fn compress_into_a_sink() {
    let mut fs = fs();
    fs.create_dir("/d/src").unwrap();
    fs.put("/d/src/a", b"first");
    fs.put("/d/src/out", b"the archive itself");
    let out = Shared::default();
    let options = CompressOptions { format: Format::TarGz, tag: 1, max_name: MAX_NAME };
    // an empty name takes what is in the folder
    let sources = [("/d/src".to_string(), String::new())];
    let mut job = Compress::to_sink(&sources, Box::new(out.clone()), vec!["/d/src/out".into()], options);
    while !job.step(&mut fs).unwrap() {}
    assert_eq!((job.result(), job.current()), (Some(""), "a"));
    let names: Vec<String> = list(&out.0.borrow(), "x.tar.gz").unwrap().into_iter().map(|(e, _)| e.name).collect();
    assert_eq!(names, ["a"]);
    assert_eq!(fs.paths(), ["/d/src", "/d/src/a", "/d/src/out"]);
}

#[test]
fn plain_gzip_from_a_stream() {
    let text = b"one gzip member ".repeat(5000);
    let mut packed = Vec::new();
    for _ in 0..2 {
        let mut w = GzipWriter::new(0);
        w.write(&text, &mut packed).unwrap();
        w.finish(&mut packed).unwrap();
    }
    let mut r = GzipReader::new(Box::new(Pipe(packed, 0)));
    let (mut got, mut buf) = (Vec::new(), [0; 3000]);
    loop {
        match r.read(&mut buf).unwrap() {
            0 => break,
            n => got.extend_from_slice(&buf[..n]),
        }
    }
    assert_eq!(got, text.repeat(2));
    assert_eq!(GzipReader::new(Box::new(&b"plain text"[..])).read(&mut buf), Err(Error::NotArchive));
}
