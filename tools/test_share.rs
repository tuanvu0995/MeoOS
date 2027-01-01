// Host tests of the sharing server's protocol code and of the QR encoder (run by tools/test-share.sh).
extern crate alloc;
#[path = "../rust/c3apps/src/share/digest.rs"]
mod digest;
#[path = "../rust/c3apps/src/share/http.rs"]
mod http;
#[path = "../rust/c3apps/src/share/pages.rs"]
mod pages;
#[path = "../sdk/rust/meokit/src/qr.rs"]
mod qr;

use digest::{Guard, Verdict};

extern "C" {
    fn md5_hex(data: *const u8, n: usize, out: *mut u8);
}

fn md5(data: &[u8]) -> String {
    let mut out = [0u8; 33];
    unsafe { md5_hex(data.as_ptr(), data.len(), out.as_mut_ptr()) };
    String::from_utf8_lossy(&out[..32]).into_owned()
}

#[test]
fn md5_of_known_texts() {
    assert_eq!(md5(b""), "d41d8cd98f00b204e9800998ecf8427e");
    assert_eq!(md5(b"abc"), "900150983cd24fb0d6963f7d28e17f72");
    assert_eq!(md5(&[b'a'; 1000]), "cabe45dcc9ae5b66ba86600cca6b8ba8");
}

#[test]
fn request_heads() {
    let r = http::parse(b"PUT /a%20b HTTP/1.1\r\nContent-Length: 5\r\nExpect: 100-continue\r\n\r\n").unwrap();
    assert_eq!((r.method.as_str(), r.target.as_str(), r.length()), ("PUT", "/a%20b", Ok(5)));
    assert!(r.keep_alive() && !r.chunked());
    for bad in ["GET /\r\n\r\n", "GET / HTTP/1.1 x\r\n\r\n", "GET / HTTP/1.1\r\nBad header: x\r\n\r\n"] {
        assert!(http::parse(bad.as_bytes()).is_none(), "{}", bad);
    }
    // two ways to say how long the body is are how requests are smuggled
    for bad in ["Content-Length: 1\r\nContent-Length: 2", "Content-Length: 1\r\nTransfer-Encoding: chunked", "Content-Length: +1", "Transfer-Encoding: gzip"] {
        let head = format!("PUT / HTTP/1.1\r\n{}\r\n\r\n", bad);
        assert_eq!(http::parse(head.as_bytes()).unwrap().length(), Err(()), "{}", bad);
    }
}

#[test]
fn chunked_bodies_in_any_pieces() {
    let wire = b"4\r\nWiki\r\n5;x=1\r\npedia\r\n0\r\nT: 1\r\n\r\nrest";
    for step in 1..wire.len() {
        let (mut c, mut body, mut at) = (http::Chunks::default(), Vec::new(), 0);
        while !c.done() {
            let end = (at + step).min(wire.len());
            let (used, data) = c.feed(&wire[at..end]).unwrap();
            body.extend_from_slice(data);
            at += used;
        }
        assert_eq!((body.as_slice(), &wire[at..]), (&b"Wikipedia"[..], &b"rest"[..]), "step {}", step);
    }
    assert!(http::Chunks::default().feed(b"zz\r\n").is_err());
}

#[test]
fn addresses() {
    assert_eq!(http::segments("/Pictures/a%20b.jpg?x=1").unwrap(), ["Pictures", "a b.jpg"]);
    assert_eq!(http::segments("http://192.0.2.1:80/Music/").unwrap(), ["Music"]);
    assert_eq!(http::segments("//a/./b").unwrap(), ["a", "b"]);
    for bad in ["/a/../b", "/a/%2e%2e/b", "/a%2fb", "/a%00", "/%ff", "/a%4"] {
        assert!(http::segments(bad).is_none(), "{}", bad);
    }
    assert_eq!(http::encode("/a b/é"), "/a%20b/%C3%A9");
}

#[test]
fn ranges_and_dates() {
    assert_eq!(http::range("bytes=0-3", 10), Some(Ok((0, 3))));
    assert_eq!(http::range("bytes=4-", 10), Some(Ok((4, 9))));
    assert_eq!(http::range("bytes=-3", 10), Some(Ok((7, 9))));
    assert_eq!(http::range("bytes=10-", 10), Some(Err(())));
    assert_eq!(http::range("bytes=0-1,3-4", 10), None);
    assert_eq!(http::date(0), "Thu, 01 Jan 1970 00:00:00 GMT");
    assert_eq!(http::date(1_798_275_723), "Sat, 26 Dec 2026 09:02:03 GMT");
}

fn answer(nonce: &str, nc: &str, method: &str, uri: &str, password: &str) -> String {
    let ha1 = md5(format!("sen:MeoOS Pictures:{}", password).as_bytes());
    let ha2 = md5(format!("{}:{}", method, uri).as_bytes());
    let response = md5(format!("{}:{}:{}:c:auth:{}", ha1, nonce, nc, ha2).as_bytes());
    format!("Digest username=\"sen\", realm=\"MeoOS Pictures\", nonce=\"{}\", uri=\"{}\", qop=auth, nc={}, cnonce=\"c\", response=\"{}\"", nonce, uri, nc, response)
}

#[test]
fn digest_grants_once_and_slows_guessing() {
    let ha1 = md5(b"sen:MeoOS Pictures:correct horse");
    let who = ("sen", "MeoOS Pictures", ha1.as_str());
    let addr = [10, 0, 0, 2];
    let mut g = Guard::default();
    let nonce = g.issue([7; 16], 0);
    let check = |g: &mut Guard, h: &str, now| g.check(md5, Some(h), "GET", "/Pictures", who, addr, now);
    let good = answer(&nonce, "00000002", "GET", "/Pictures", "correct horse");
    assert_eq!(check(&mut g, &good, 1), Verdict::Granted);
    assert_eq!(check(&mut g, &good, 2), Verdict::Challenge { stale: false }, "a request heard again");
    let earlier = answer(&nonce, "00000001", "GET", "/Pictures", "correct horse");
    assert_eq!(check(&mut g, &earlier, 3), Verdict::Granted, "counts may arrive out of order");
    let basic = g.check(md5, Some("Basic c2VuOmNvcnJlY3QgaG9yc2U="), "GET", "/Pictures", who, addr, 4);
    assert_eq!(basic, Verdict::Challenge { stale: false });
    let other = answer(&nonce, "00000003", "GET", "/Other", "correct horse");
    assert_eq!(check(&mut g, &other, 5), Verdict::Challenge { stale: false }, "signed for another address");
    let old = answer("0000", "00000001", "GET", "/Pictures", "correct horse");
    assert_eq!(check(&mut g, &old, 6), Verdict::Challenge { stale: true });
    for i in 0..5 {
        let wrong = answer(&nonce, &format!("{:08x}", 10 + i), "GET", "/Pictures", "wrong");
        assert_eq!(check(&mut g, &wrong, 10), Verdict::Challenge { stale: false });
    }
    let right = answer(&nonce, "00000020", "GET", "/Pictures", "correct horse");
    assert_eq!(check(&mut g, &right, 11), Verdict::Wait(1), "even the right one waits");
    assert_eq!(check(&mut g, &right, 2000), Verdict::Granted);
}

#[test]
fn pages_escape_names() {
    let item = |name| pages::Item { name, dir: false, size: 1536, time: 0 };
    let page = pages::listing("<i>", "/S", false, [item("a\"<script>.txt")].into_iter());
    assert!(!page.contains("<script>.txt") && page.contains("&lt;script&gt;") && page.contains("1.5K"));
    assert!(page.contains("Read only") && !page.contains("Upload"));
    assert!(pages::listing("S", "/S", true, [].into_iter()).contains("Upload"));
    let prop = pages::prop("/S/a&b", &item("a&b"));
    assert!(prop.contains("<D:href>/S/a%26b</D:href>") && prop.contains("a&amp;b"));
}

#[test]
fn qr_codes() {
    let code = qr::encode(b"http://192.0.2.20/Pictures").unwrap();
    assert_eq!(code.size, 25);
    // the finder patterns, and the dark module
    for (x, y) in [(0, 0), (24, 0), (0, 24), (3, 3), (8, 17)] {
        assert!(code.get(x, y), "{} {}", x, y);
    }
    assert!(!code.get(7, 7) && !code.get(1, 1));
    assert!(qr::encode(&[b'a'; 106]).is_some() && qr::encode(&[b'a'; 107]).is_none());
    // for a look with another reader: QR_OUT=<file> writes the code as a PBM picture
    if let Ok(path) = std::env::var("QR_OUT") {
        let (n, k) = (code.size + 8, 8);
        let mut s = format!("P1\n{} {}\n", n * k, n * k);
        for y in 0..n * k {
            for x in 0..n * k {
                let (cx, cy) = ((x / k).wrapping_sub(4), (y / k).wrapping_sub(4));
                s.push(if cx < code.size && cy < code.size && code.get(cx, cy) { '1' } else { '0' });
                s.push(' ');
            }
            s.push('\n');
        }
        std::fs::write(path, s).unwrap();
    }
}
