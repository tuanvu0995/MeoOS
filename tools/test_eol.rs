// Host test wrapper for the line endings of text files (run by tools/test-input.sh).
extern crate alloc;
#[path = "../rust/c3apps/src/eol.rs"]
mod eol;
use eol::Eol;

/// The bytes `write_to` hands over, joined.
fn to_file(eol: Eol, text: &str) -> String {
    let mut out = Vec::new();
    let n = eol.write_to(text, |b| -> Result<(), ()> { out.extend_from_slice(b); Ok(()) }).unwrap();
    assert_eq!(n, out.len());
    String::from_utf8(out).unwrap()
}

#[test]
fn detect() {
    assert_eq!(Eol::detect(""), Eol::Lf);
    assert_eq!(Eol::detect("one line"), Eol::Lf);
    assert_eq!(Eol::detect("a\nb\n"), Eol::Lf);
    assert_eq!(Eol::detect("a\r\nb\r\n"), Eol::Crlf);
    assert_eq!(Eol::detect("a\r\nb"), Eol::Crlf);
    assert_eq!(Eol::detect("a\r\nb\n"), Eol::Mixed);
    assert_eq!(Eol::detect("a\rb\n"), Eol::Lf); // a lone CR is not a line ending here
}

#[test]
fn round_trip_keeps_the_file() {
    for file in ["", "a", "a\n", "a\nb", "a\r\nb\r\n", "a\r\n\r\nb", "a\r\nb\n", "a\rb\r\n", "\r\n"] {
        let e = Eol::detect(file);
        let ed = e.to_editor(String::from(file));
        if e == Eol::Crlf {
            assert!(!ed.contains('\r') || file.replace("\r\n", "").contains('\r'), "{:?}", file);
        }
        assert_eq!(to_file(e, &ed), file, "{:?}", file);
    }
}

#[test]
fn edits_get_the_file_endings() {
    let e = Eol::detect("a\r\nb\r\n");
    let mut ed = e.to_editor(String::from("a\r\nb\r\n"));
    ed.push_str("c\n");
    assert_eq!(to_file(e, &ed), "a\r\nb\r\nc\r\n");
    assert_eq!(to_file(Eol::Lf, "a\nb\n"), "a\nb\n");
    assert_eq!(Eol::Crlf.name(), "CRLF");
}

#[test]
fn a_long_converted_text_goes_through_in_pieces() {
    // line breaks and a long line across the edges of the buffer
    let text = format!("{}\n{}\n", "a\n".repeat(40_000), "x".repeat(100_000));
    let mut largest = 0;
    let mut out = Vec::new();
    Eol::Crlf.write_to(&text, |b| -> Result<(), ()> { largest = largest.max(b.len()); out.extend_from_slice(b); Ok(()) }).unwrap();
    assert_eq!(out, text.replace('\n', "\r\n").into_bytes());
    assert!(largest <= 32 * 1024);
}

#[test]
fn a_refused_piece_stops_the_writing() {
    let mut calls = 0;
    let r = Eol::Crlf.write_to(&"a\n".repeat(100_000), |_| { calls += 1; Err("full") });
    assert_eq!((r, calls), (Err("full"), 1));
}
