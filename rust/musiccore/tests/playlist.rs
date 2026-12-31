//! M3U8 files, ours and those of other programs.
use musiccore::playlist::*;

const FOLDER: &str = "/home/meo/Music/Playlists";

fn paths(e: &[Entry]) -> Vec<&str> {
    e.iter().map(|e| e.path.as_str()).collect()
}

#[test]
fn there_and_back() {
    let list: Vec<Entry> = [
        ("/home/meo/Music/Mai/Đêm trắng.mp3", "Mai - Đêm trắng", Some(200)),
        ("/media/usb/a.mp3", "", None),
        ("/home/meo/Music/Playlists/#1.mp3", "One", None),
        ("/home/meo/Music/Playlists/a\\b.mp3", "", None),
        ("https://example.com/s.ogg", "Radio", None),
    ]
    .into_iter()
    .map(|(p, l, s)| Entry::new(p, l, s).unwrap())
    .collect();
    let file = write(&list, FOLDER);
    assert!(
        file.contains("\n#EXTINF:200,Mai - Đêm trắng\n../Mai/Đêm trắng.mp3\n/media/usb/a.mp3\n"),
        "{file}"
    );
    assert_eq!(read(file.as_bytes(), FOLDER), list);
    assert!(Entry::new("/a\nb.mp3", "", None).is_none());
}

#[test]
fn files_of_other_programs() {
    let file = b"\xef\xbb\xbf#EXTM3U\r\n#EXTINF:-1 tvg-id=\"x\",A, B\r\n#EXTGRP:Rock\r\n..\\Mai\\x.mp3\r\n\r\n\
        #EXTINF:12.7,C\r\nfile:///home/meo/Music/a%20b%C3%A9.mp3\r\n./Caf\xe9.mp3\nlast.mp3";
    let list = read(file, FOLDER);
    assert_eq!(
        paths(&list),
        [
            "/home/meo/Music/Mai/x.mp3",
            "/home/meo/Music/a bé.mp3",
            "/home/meo/Music/Playlists/Café.mp3",
            "/home/meo/Music/Playlists/last.mp3"
        ]
    );
    assert_eq!((list[0].label.as_str(), list[0].seconds), ("A, B", None));
    assert_eq!((list[1].label.as_str(), list[1].seconds), ("C", Some(12)));
    assert_eq!(list[0].other, ["#EXTGRP:Rock"]);
    assert!(write(&list, FOLDER).contains("#EXTGRP:Rock\n"));
}

#[test]
fn any_bytes_can_be_read() {
    let mut r = 77u64;
    for _ in 0..200_000 {
        let data: Vec<u8> = (0..60)
            .map(|_| {
                r ^= r << 13;
                r ^= r >> 7;
                r ^= r << 17;
                b"\n\r#/\\.:%a4,\xff\xc3\xa9 E"[(r >> 9) as usize % 16]
            })
            .collect();
        let list = read(&data, FOLDER);
        // what was read once comes back the same from our own file
        let own = write(&list, FOLDER);
        let again = read(own.as_bytes(), FOLDER);
        assert_eq!(paths(&again), paths(&list), "{own:?}");
    }
}

#[test]
fn names() {
    assert_eq!(clean_name("  ..AC/DC \n").as_deref(), Some("AC-DC"));
    assert_eq!(clean_name(" .. "), None);
    assert_eq!(clean_name(&"ê".repeat(80)).unwrap().len(), 100);
    let taken = ["Mix", "Mix 2"];
    assert_eq!(free_name("Mix", |n| taken.contains(&n)), "Mix 3");
    assert_eq!(free_name("Late", |n| taken.contains(&n)), "Late");
    let long = "x".repeat(100);
    assert_eq!(free_name(&long, |n| n == long).len(), 100);
}

#[test]
fn dragging() {
    let moved = |picked: &[usize], to| {
        let mut v = vec!['a', 'b', 'c', 'd', 'e'];
        let at = move_items(&mut v, picked, to);
        (v.into_iter().collect::<String>(), at)
    };
    assert_eq!(moved(&[0], 3), ("bcade".into(), 2));
    assert_eq!(moved(&[3, 4], 1), ("adebc".into(), 1));
    assert_eq!(moved(&[1, 3], 5), ("acebd".into(), 3));
    assert_eq!(moved(&[1, 3], 2), ("abdce".into(), 1));
    assert_eq!(moved(&[2], 2), ("abcde".into(), 2));
}
