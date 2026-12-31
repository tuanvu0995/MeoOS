//! Writes a PDF file for tools/print-test.py: a red picture with a white margin, and a page of text.
//!
//! usage: sample <file> [<password>]

use c3pixel::frame::Frame;
use c3pixel::jpeg_enc::{encode, Source as Jpeg, Subsampling};
use printkit::compose::{self, Marks};
use printkit::pdf::{Info, Writer};
use printkit::setup::{Margins, Setup};
use printkit::text::{Lines, Options, Run, TextDoc};
use printkit::Source;

struct Red;

impl Source for Red {
    fn name(&self) -> &str {
        "sample"
    }
    fn pages(&self) -> usize {
        1
    }
    fn size(&self, _: usize) -> (u32, u32) {
        (59528, 84189)
    }
    fn render(&mut self, _: usize, width: u32, height: u32) -> Option<Vec<u32>> {
        Some(vec![0x00FF_0000; (width * height) as usize])
    }
}

struct Words;

/// The text of the second page; tools/print-test.py knows it.
const WORDS: [&str; 3] = ["Printed text stays text", "Ti\u{1ebf}ng Vi\u{1ec7}t: \u{111}\u{1b0}\u{1ee3}c, ng\u{1ef9} \u{2014} e\u{301}", "\tfn main() {}"];

impl Lines for Words {
    fn name(&self) -> &str {
        "words.txt"
    }
    fn count(&self) -> usize {
        WORDS.len()
    }
    fn line(&mut self, index: usize, out: &mut String, runs: &mut Vec<Run>) {
        out.push_str(WORDS[index]);
        if index == 2 {
            runs.push(Run { start: 1, end: 3, color: 0x0000_00C0 });
        }
    }
}

/// Not random at all: a test file needs no secret.
fn counting(buffer: &mut [u8]) -> bool {
    buffer.iter_mut().enumerate().for_each(|(i, b)| *b = i as u8);
    true
}

fn main() {
    let mut args = std::env::args().skip(1);
    let path = args.next().expect("usage: sample <file> [<password>]");
    let password = args.next().unwrap_or_default();
    let setup = Setup { margins: Margins::Normal, ..Setup::default() };
    let marks = Marks { title: "", date: "", text: &compose::no_text };
    let sheet = compose::sheet(&setup, &mut Red, &[0], 0, 7200, &marks).expect("sheet");
    let frame = Frame::new(&sheet.pixels, sheet.width, sheet.height, sheet.width).expect("frame");
    let jpeg = encode(&Jpeg::Xrgb(frame), 90, Subsampling::S420).expect("JPEG");
    let info = Info { title: "Sample", author: "Tester", created: "20261226100000" };
    let mut writer = Writer::new(&info, &password, counting).expect("writer");
    writer.page(setup.sheet(), &jpeg, (sheet.width, sheet.height)).expect("page");
    let text_setup = Setup { line_numbers: true, ..Setup::text() };
    let mut words = Words;
    let mut doc = TextDoc::new(&mut words, Options { line_numbers: true, tab_width: 4, bold_first: true });
    assert_eq!(doc.paginate(&text_setup, false), 1);
    doc.write(&mut writer, &text_setup, 0, "words.txt", "26 Dec 2026", 0, 1).expect("text page");
    doc.finish(&mut writer).expect("font");
    std::fs::write(path, writer.finish().expect("file")).expect("write");
}
