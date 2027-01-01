// Host test wrapper for the answer of the file chooser (run by tools/test-input.sh).
extern crate alloc;
#[path = "../sdk/rust/meokit/src/chooserproto.rs"]
mod proto;
use proto::*;

#[test]
fn answers() {
    for path in ["/root/notes.md", "/root/two words", "/root/a\nb", "/"] {
        let bytes = encode(Some(path));
        assert_eq!(decode(&bytes, false), Reply::Chosen(path.into()));
        // every part of an answer: more may come, or the chooser ended too soon
        for n in 0..bytes.len() {
            assert_eq!(decode(&bytes[..n], false), Reply::More);
            assert_eq!(decode(&bytes[..n], true), Reply::Cancelled);
        }
    }
    assert_eq!(decode(&encode(None), false), Reply::Cancelled);
}

#[test]
fn bad_answers() {
    let long = format!("/{}", "a".repeat(MAX_PATH));
    assert_eq!(encode(Some(&long)), encode(None));
    assert_eq!(decode(b"X", false), Reply::Cancelled);
    assert_eq!(decode(b"P\xff\xff\xff\xff", false), Reply::Cancelled);
    assert_eq!(decode(b"P\x03\0\0\0abc", true), Reply::Cancelled); // not absolute
    assert_eq!(decode(b"P\x02\0\0\0/\0", true), Reply::Cancelled);
    assert_eq!(decode(b"P\x02\0\0\0/\xff", true), Reply::Cancelled);
    assert!(MAX_REPLY >= encode(Some(&format!("/{}", "a".repeat(MAX_PATH - 1)))).len());
}

#[test]
fn filters() {
    for f in [Filter::All, Filter::Text, Filter::Pictures, Filter::Only("Subtitles", "srt,vtt")] {
        assert_eq!(Filter::from_word(f.word().leak()), f);
    }
    for wrong in ["?", "only:", "only:Name", "only::srt", "only:Name:"] {
        assert_eq!(Filter::from_word(wrong), Filter::All, "{wrong}");
    }
    assert!(has_ending("film.SRT", "srt,vtt") && has_ending("a.b.vtt", "srt,vtt"));
    for other in ["srt", "film.srt.bak", "film.sr", "film."] {
        assert!(!has_ending(other, "srt,vtt"), "{other}");
    }
}
