//! Writing a PDF file whose pages are pictures (JPEG), with an optional password: AES-256, revision 6 of the
//! standard security handler (ISO 32000-2, 7.6).
//!
//! A page is either a picture (JPEG) or text set in an embedded font, which can be selected and searched.

use aes::cipher::{BlockCipherEncrypt, KeyInit};
use aes::{Aes128, Aes256};
use alloc::format;
use alloc::string::String;
use alloc::vec::Vec;
use sha2::{Digest, Sha256, Sha384, Sha512};

pub use crate::ttf::Metrics;

/// The longest password, in bytes of UTF-8; the rest does not count (ISO 32000-2, 7.6.4.3.2).
const MAX_PASSWORD: usize = 127;

pub struct Info<'a> {
    pub title: &'a str,
    pub author: &'a str,
    /// "YYYYMMDDHHmmSS" or empty.
    pub created: &'a str,
}

/// Where the random bytes of a protected file come from. It fills the whole buffer or returns false.
pub type Random = fn(&mut [u8]) -> bool;

/// The parts of an embedded TrueType font.
pub struct Embedded<'a> {
    /// The font program, compressed, and its length before that.
    pub program: &'a [u8],
    pub length: usize,
    /// The compressed map from glyph numbers to characters, which makes the text searchable.
    pub unicode: &'a [u8],
    pub metrics: Metrics,
}

pub struct Writer {
    out: Vec<u8>,
    /// The file offset of each object, object 1 first.
    offsets: Vec<usize>,
    /// The object numbers of the pages.
    pages: Vec<usize>,
    info: Vec<(&'static str, Vec<u8>)>,
    lock: Option<Lock>,
    random: Random,
    /// The object number text pages name their font by; 0 before the first one.
    font: usize,
}

struct Lock {
    key: [u8; 32],
    dictionary: String,
}

/// The first objects have fixed numbers; they are written last, when what they name is known.
const CATALOG: usize = 1;
const PAGES: usize = 2;
const INFO: usize = 3;

impl Writer {
    /// A new file. An empty `password` leaves it open. `None`: no random bytes.
    pub fn new(info: &Info, password: &str, random: Random) -> Option<Writer> {
        let lock = if password.is_empty() { None } else { Some(Lock::new(password.as_bytes(), random)?) };
        let mut entries = Vec::new();
        for (key, value) in [("Title", info.title), ("Author", info.author)] {
            if !value.is_empty() {
                entries.push((key, utf16(value)));
            }
        }
        entries.push(("Producer", b"c3os".to_vec()));
        if !info.created.is_empty() {
            entries.push(("CreationDate", format!("D:{}", info.created).into_bytes()));
        }
        let out = b"%PDF-1.7\n%\xE2\xE3\xCF\xD3\n".to_vec();
        Some(Writer { out, offsets: alloc::vec![0; INFO], pages: Vec::new(), info: entries, lock, random, font: 0 })
    }

    fn next(&mut self) -> usize {
        self.offsets.push(0);
        self.offsets.len()
    }

    fn begin(&mut self, object: usize) {
        self.offsets[object - 1] = self.out.len();
        self.text(&format!("{} 0 obj\n", object));
    }

    fn text(&mut self, s: &str) {
        self.out.extend_from_slice(s.as_bytes());
    }

    /// The bytes of a string or stream as they stand in the file.
    fn sealed(&self, data: &[u8]) -> Option<Vec<u8>> {
        let Some(lock) = &self.lock else { return Some(data.to_vec()) };
        let mut iv = [0u8; 16];
        if !(self.random)(&mut iv) {
            return None;
        }
        let pad = 16 - data.len() % 16;
        let mut out = Vec::new();
        out.try_reserve_exact(16 + data.len() + pad).ok()?;
        out.extend_from_slice(&iv);
        out.extend_from_slice(data);
        out.resize(16 + data.len() + pad, pad as u8);
        cbc256(&lock.key, &iv, &mut out[16..]);
        Some(out)
    }

    fn stream(&mut self, object: usize, entries: &str, data: &[u8]) -> Option<()> {
        let data = self.sealed(data)?;
        self.begin(object);
        self.text(&format!("<<{}/Length {}>>\nstream\n", entries, data.len()));
        self.out.try_reserve(data.len() + 4096).ok()?;
        self.out.extend_from_slice(&data);
        self.text("\nendstream\nendobj\n");
        Some(())
    }

    /// Add a page of `size` (hundredths of a point) that shows `jpeg`, `pixels` wide and high.
    pub fn page(&mut self, size: (i64, i64), jpeg: &[u8], pixels: (usize, usize)) -> Option<()> {
        let (page, contents, image) = (self.next(), self.next(), self.next());
        let (w, h) = (points(size.0), points(size.1));
        let draw = format!("q {} 0 0 {} 0 0 cm /Im Do Q", w, h);
        self.stream(contents, "", draw.as_bytes())?;
        let entries = format!(
            "/Type/XObject/Subtype/Image/Width {}/Height {}/ColorSpace/DeviceRGB/BitsPerComponent 8/Filter/DCTDecode",
            pixels.0, pixels.1
        );
        self.stream(image, &entries, jpeg)?;
        self.begin(page);
        self.text(&format!(
            "<</Type/Page/Parent {} 0 R/MediaBox[0 0 {} {}]/Contents {} 0 R/Resources<</XObject<</Im {} 0 R>>>>>>\nendobj\n",
            PAGES, w, h, contents, image
        ));
        self.pages.push(page);
        Some(())
    }

    /// Add a page of `size` that draws `content` (a compressed content stream) with the font `F` of
    /// [`Writer::font`].
    pub fn text_page(&mut self, size: (i64, i64), content: &[u8]) -> Option<()> {
        if self.font == 0 {
            self.font = self.next();
        }
        let (page, contents) = (self.next(), self.next());
        self.stream(contents, "/Filter/FlateDecode", content)?;
        self.begin(page);
        self.text(&format!(
            "<</Type/Page/Parent {} 0 R/MediaBox[0 0 {} {}]/Contents {} 0 R/Resources<</Font<</F {} 0 R>>>>>>\nendobj\n",
            PAGES, points(size.0), points(size.1), contents, self.font
        ));
        self.pages.push(page);
        Some(())
    }

    /// The font of the text pages, once, after the last of them.
    pub fn font(&mut self, font: &Embedded) -> Option<()> {
        let (descendant, descriptor, file, unicode) = (self.next(), self.next(), self.next(), self.next());
        let name = "PRINTA+JetBrainsMono";
        self.stream(file, &format!("/Filter/FlateDecode/Length1 {}", font.length), font.program)?;
        self.stream(unicode, "/Filter/FlateDecode", font.unicode)?;
        self.begin(descriptor);
        let m = &font.metrics;
        self.text(&format!(
            "<</Type/FontDescriptor/FontName/{}/Flags 5/FontBBox[{} {} {} {}]/ItalicAngle 0/Ascent {}/Descent {}\
             /CapHeight {}/StemV 80/FontFile2 {} 0 R>>\nendobj\n",
            name, m.bbox[0], m.bbox[1], m.bbox[2], m.bbox[3], m.ascent, m.descent, m.ascent, file
        ));
        // the two names are strings, which a protected file encrypts like every other
        let (registry, ordering) = (hex(&self.sealed(b"Adobe")?), hex(&self.sealed(b"Identity")?));
        self.begin(descendant);
        self.text(&format!(
            "<</Type/Font/Subtype/CIDFontType2/BaseFont/{}/CIDSystemInfo<</Registry<{}>/Ordering<{}>/Supplement 0>>\
             /FontDescriptor {} 0 R/DW {}/CIDToGIDMap/Identity>>\nendobj\n",
            name, registry, ordering, descriptor, m.advance
        ));
        self.begin(self.font);
        self.text(&format!(
            "<</Type/Font/Subtype/Type0/BaseFont/{}/Encoding/Identity-H/DescendantFonts[{} 0 R]/ToUnicode {} 0 R>>\n\
             endobj\n",
            name, descendant, unicode
        ));
        Some(())
    }

    /// The whole file.
    pub fn finish(mut self) -> Option<Vec<u8>> {
        self.begin(CATALOG);
        self.text(&format!("<</Type/Catalog/Pages {} 0 R>>\nendobj\n", PAGES));
        let kids: Vec<String> = self.pages.iter().map(|p| format!("{} 0 R", p)).collect();
        self.begin(PAGES);
        self.text(&format!("<</Type/Pages/Kids[{}]/Count {}>>\nendobj\n", kids.join(" "), kids.len()));
        let mut entries = String::new();
        for (key, value) in core::mem::take(&mut self.info) {
            entries.push_str(&format!("/{} <{}>", key, hex(&self.sealed(&value)?)));
        }
        self.begin(INFO);
        self.text(&format!("<<{}>>\nendobj\n", entries));
        let mut id = [0u8; 16];
        if !(self.random)(&mut id) {
            return None;
        }
        let mut trailer = format!("/Root {} 0 R/Info {} 0 R/ID[<{}><{}>]", CATALOG, INFO, hex(&id), hex(&id));
        if let Some(dictionary) = self.lock.as_ref().map(|l| l.dictionary.clone()) {
            let object = self.next();
            self.begin(object);
            self.text(&dictionary);
            self.text("\nendobj\n");
            trailer.push_str(&format!("/Encrypt {} 0 R", object));
        }
        let table = self.out.len();
        let count = self.offsets.len() + 1;
        self.text(&format!("xref\n0 {}\n0000000000 65535 f \n", count));
        for i in 0..self.offsets.len() {
            let line = format!("{:010} 00000 n \n", self.offsets[i]);
            self.text(&line);
        }
        self.text(&format!("trailer\n<</Size {}{}>>\nstartxref\n{}\n%%EOF\n", count, trailer, table));
        Some(self.out)
    }
}

impl Lock {
    fn new(password: &[u8], random: Random) -> Option<Lock> {
        let password = &password[..password.len().min(MAX_PASSWORD)];
        // the file key, the four salts and the last bytes of /Perms
        let mut r = [0u8; 32 + 4 * 8 + 4];
        if !random(&mut r) {
            return None;
        }
        let key: [u8; 32] = r[..32].try_into().ok()?;
        let salt = |i: usize| &r[32 + i * 8..40 + i * 8];
        let entry = |validation: &[u8], keying: &[u8], extra: &[u8]| {
            let mut value = hash(password, validation, extra).to_vec();
            value.extend_from_slice(validation);
            value.extend_from_slice(keying);
            let mut wrapped = key;
            cbc256(&hash(password, keying, extra), &[0; 16], &mut wrapped);
            (value, wrapped)
        };
        // the user and the owner password are the same
        let (u, ue) = entry(salt(0), salt(1), &[]);
        let (o, oe) = entry(salt(2), salt(3), &u);
        let permissions: i32 = -4; // everything is allowed
        let mut perms = [0u8; 16];
        perms[..4].copy_from_slice(&permissions.to_le_bytes());
        perms[4..8].copy_from_slice(&[0xFF; 4]);
        perms[8..12].copy_from_slice(b"Tadb");
        perms[12..].copy_from_slice(&r[64..]);
        Aes256::new(&key.into()).encrypt_block((&mut perms).into());
        let dictionary = format!(
            "<</Filter/Standard/V 5/R 6/Length 256/CF<</StdCF<</CFM/AESV3/AuthEvent/DocOpen/Length 32>>>>\
             /StmF/StdCF/StrF/StdCF/O<{}>/U<{}>/OE<{}>/UE<{}>/Perms<{}>/P {}>>",
            hex(&o),
            hex(&u),
            hex(&oe),
            hex(&ue),
            hex(&perms),
            permissions
        );
        Some(Lock { key, dictionary })
    }
}

/// The password hash of revision 6 (ISO 32000-2, algorithm 2.B).
fn hash(password: &[u8], salt: &[u8], extra: &[u8]) -> [u8; 32] {
    let mut first = Sha256::new();
    first.update(password);
    first.update(salt);
    first.update(extra);
    let mut k: Vec<u8> = first.finalize().to_vec();
    let mut round = 0usize;
    loop {
        let mut block = password.to_vec();
        block.extend_from_slice(&k);
        block.extend_from_slice(extra);
        let mut e = block.repeat(64);
        let key: [u8; 16] = k[..16].try_into().unwrap_or_default();
        let cipher = Aes128::new(&key.into());
        let mut chain: [u8; 16] = k[16..32].try_into().unwrap_or_default();
        for part in e.chunks_exact_mut(16) {
            for (byte, c) in part.iter_mut().zip(chain) {
                *byte ^= c;
            }
            if let Ok(part) = <&mut [u8; 16]>::try_from(part) {
                cipher.encrypt_block(part.into());
                chain = *part;
            }
        }
        k = match e[..16].iter().map(|&b| u32::from(b)).sum::<u32>() % 3 {
            0 => Sha256::digest(&e).to_vec(),
            1 => Sha384::digest(&e).to_vec(),
            _ => Sha512::digest(&e).to_vec(),
        };
        round += 1;
        if round >= 64 && usize::from(e[e.len() - 1]) + 32 <= round {
            break;
        }
    }
    let mut out = [0u8; 32];
    out.copy_from_slice(&k[..32]);
    out
}

/// AES-256 in CBC mode, in place. `data` is a multiple of 16 bytes long.
fn cbc256(key: &[u8; 32], iv: &[u8; 16], data: &mut [u8]) {
    let cipher = Aes256::new(&(*key).into());
    let mut chain = *iv;
    for part in data.chunks_exact_mut(16) {
        if let Ok(part) = <&mut [u8; 16]>::try_from(part) {
            for (byte, c) in part.iter_mut().zip(chain) {
                *byte ^= c;
            }
            cipher.encrypt_block(part.into());
            chain = *part;
        }
    }
}

fn hex(bytes: &[u8]) -> String {
    const DIGITS: &[u8; 16] = b"0123456789ABCDEF";
    bytes.iter().flat_map(|&b| [DIGITS[usize::from(b >> 4)] as char, DIGITS[usize::from(b & 15)] as char]).collect()
}

/// A text string of the file: UTF-16 with its byte order mark.
fn utf16(s: &str) -> Vec<u8> {
    core::iter::once(0xFEFF).chain(s.encode_utf16()).flat_map(u16::to_be_bytes).collect()
}

/// Hundredths of a point as the file writes points.
fn points(cpt: i64) -> String {
    format!("{}.{:02}", cpt / 100, cpt % 100)
}

#[cfg(test)]
mod tests {
    use super::*;

    fn counting(buf: &mut [u8]) -> bool {
        for (i, b) in buf.iter_mut().enumerate() {
            *b = i as u8;
        }
        true
    }

    fn find(file: &[u8], what: &str) -> bool {
        file.windows(what.len()).any(|w| w == what.as_bytes())
    }

    fn document(password: &str) -> Vec<u8> {
        let info = Info { title: "Trial", author: "", created: "20261226100000" };
        let mut w = Writer::new(&info, password, counting).unwrap();
        w.page((59528, 84189), b"not really a picture", (10, 20)).unwrap();
        w.finish().unwrap()
    }

    #[test]
    fn the_table_names_every_object() {
        let file = document("");
        assert!(find(&file, "/MediaBox[0 0 595.28 841.89]") && find(&file, "/Count 1"));
        assert!(find(&file, "not really a picture") && !find(&file, "/Encrypt"));
        let text: String = file.iter().map(|&b| b as char).collect();
        let table = &text[text.rfind("xref\n").unwrap()..];
        for (i, line) in table.lines().skip(3).take_while(|l| l.ends_with("n ")).enumerate() {
            let at: usize = line[..10].parse().unwrap();
            // positions count bytes; the characters of `text` are one each
            assert!(text.chars().skip(at).collect::<String>().starts_with(&format!("{} 0 obj", i + 1)), "{}", i + 1);
        }
    }

    #[test]
    fn a_password_hides_the_contents() {
        let file = document("secret");
        assert!(find(&file, "/CFM/AESV3") && find(&file, "/Encrypt"));
        assert!(!find(&file, "not really a picture"));
    }
}
