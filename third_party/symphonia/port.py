#!/usr/bin/env python3
"""Rebuild this directory from the published Symphonia crates, changed so that they build without `std`.

    python3 third_party/symphonia/port.py [directory with the .crate files]

Without an argument the crates are downloaded from crates.io. Every crate is checked against the SHA-256 below.
To move to a new Symphonia version: change VERSION and the hashes, run this script, then run the tests of
rust/audiodec. A replacement that no longer finds its text stops the script. README.c3os lists the changes.
"""
import hashlib
import io
import re
import shutil
import sys
import tarfile
import urllib.request
from pathlib import Path

VERSION = "0.6.1"
CRATES = {
    "core": "01c412864d599d4750d0c3d684d7e093ec05e5309681ef5252cc1096a437f6e0",
    "common": "2acc3fcc18ec9b8cdd48614e259c4cf0d27b71d41e5d9b120b42c5adab12d7c4",
    "metadata": "83713a97705d77bdef7cdbc0768fd6e5a54e4cd7e48d60a806ae85639e2c87c6",
    "bundle-mp3": "98ea5ffc8716bff677dfb3b01b420c7b758de901a72b8c330bf2040ab74b4add",
    "bundle-flac": "6405d5c34ff6f8f7ca08a4101efe66d21e180f7322ef9359900a0e55698a7892",
    "codec-vorbis": "73d90b4fcf796137cc683c538282804ff9629f8ad9dbfd881fcbba331ac4e986",
    "codec-pcm": "e04ba75686acbe43542fdd374571195f0530c0b7785ca25cc6840e9c6c4b6eea",
    "format-ogg": "0b5495e7f7e3c7035328d82b6d6e377eef289bb0c4105bdeb557fc93a833f994",
    "format-riff": "1ff70929083a8c1a5f6cd7c904b6071c7914ad04739b510c2f7239dfc9b7dabe",
}
HERE = Path(__file__).resolve().parent
PRELUDE = "#[allow(unused_imports)]\nuse std::prelude::v1::*;\n"

MANIFEST_END = '''

[dependencies.c3std]
path = "../c3std"

# vendored code: its warnings are upstream's business
[lints.rust]
warnings = "allow"
'''

GENRE = '''pub fn parse_id3v2_genre(v: Arc<String>) -> StandardTagPair {
    use crate::utils::id3v1::get_genre_name;

    // Accepts "<NUMBER>", "<NAME>", "(<NUMBER>)" and "(<NUMBER>)<NAME>".
    let is_num = |s: &str| !s.is_empty() && s.bytes().all(|b| b.is_ascii_digit());
    let (num, name) = match v.strip_prefix('(').and_then(|s| s.split_once(')')) {
        Some((num, name)) if is_num(num) => (num, name),
        _ if is_num(&v) => (v.as_str(), ""),
        _ => ("", v.as_str()),
    };
    let name = if name.is_empty() { num.parse::<u8>().ok().and_then(get_genre_name) } else { Some(name.to_owned()) };

    // Fallback to the original value for the genre if one could not be parsed.
    let genre = name.map(|name| StandardTag::Genre(Arc::new(name))).unwrap_or_else(|| StandardTag::Genre(v));

    [Some(genre), None]
}
'''
M_OF_N = '''fn parse_m_of_n(v: Arc<String>) -> (Option<u64>, Option<u64>) {
    let is_num = |s: &str| !s.is_empty() && s.bytes().all(|b| b.is_ascii_digit());
    let (m, n) = match v.split_once('/') {
        Some((m, n)) if is_num(m) && is_num(n) => (m, n),
        None if is_num(&v) => (v.as_str(), ""),
        _ => ("", ""),
    };
    (m.parse().ok(), n.parse().ok())
}
'''
# the largest value whose power `dimensions` is not above `entries`; upstream's check of its own result can panic
LOOKUP1 = '''fn lookup1_values(entries: u32, dimensions: u16) -> u32 {
    let fits = |v: u32| v.checked_pow(u32::from(dimensions)).is_some_and(|p| p <= entries);
    let mut value = (entries as f32).powf(1.0f32 / f32::from(dimensions.max(1))) as u32;
    while value > 0 && !fits(value) {
        value -= 1;
    }
    while dimensions > 0 && fits(value + 1) {
        value += 1;
    }
    value
}
'''
CODEBOOK_ENTRIES = "let codebook_entries = bs.read_bits_leq32(24)?;\n"
# libvorbis has the same limit; without it a few bytes can ask for terabytes
CODEBOOK_LIMIT = CODEBOOK_ENTRIES + '''
        if ilog(u32::from(codebook_dimensions)) + ilog(codebook_entries) > 24 {
            return decode_error("vorbis: codebook too large");
        }
'''
# Faults of upstream that the tests of rust/audiodec found: file, old text, new text.
FIXES = [
    # the INFO tags of a WAV file were read and then dropped
    ("format-riff/src/wave/mod.rs",
     "                        metadata: opts.external_data.metadata.unwrap_or_default(),\n",
     """                        metadata: {
                            let mut all = opts.external_data.metadata.unwrap_or_default();
                            all.append(&mut metadata);
                            all
                        },
"""),
    # shift by 32 and more
    ("format-riff/src/wave/chunks.rs",
     "                let channel_mask = fix_wave_channel_mask(channel_mask, num_channels);\n",
     """                if num_channels > 18 || channel_mask >> 18 != 0 {
                    return unsupported_error("wav: too many channels in mask for fmt_ext");
                }
                let channel_mask = fix_wave_channel_mask(channel_mask, num_channels);
"""),
    # the frame count of an Opus packet has six bits (RFC 6716, 3.2.5)
    ("format-ogg/src/mappings/opus.rs", "let m = byte & 0b11111;", "let m = byte & 0b111111;"),
    ("format-ogg/src/mappings/vorbis.rs", CODEBOOK_ENTRIES, CODEBOOK_LIMIT),
    ("codec-vorbis/src/codebook.rs", CODEBOOK_ENTRIES, CODEBOOK_LIMIT),
    # the first element, 0, has to be unique too: a second one gives a division by 0
    ("codec-vorbis/src/floor.rs", "        floor1_x_list.push(0);\n",
     "        floor1_x_list.push(0);\n        floor1_x_list_unique.insert(0);\n"),
    # a value outside the range is not valid and could overflow the arithmetic
    ("codec-vorbis/src/floor.rs", "let val = self.floor_y[i] as i32;", "let val = self.floor_y[i].min(range - 1) as i32;"),
    # an ordered list of lengths could run past the longest codeword
    ("codec-vorbis/src/codebook.rs",
     "                code_lens.extend(std::iter::repeat_n(cur_len as u8, num as usize));\n",
     """                if cur_len > 32 {
                    return decode_error("vorbis: codeword too long");
                }

                code_lens.extend(std::iter::repeat_n(cur_len as u8, num as usize));
"""),
]


def fetch(name, local):
    file = f"symphonia-{name}-{VERSION}.crate"
    if local:
        data = (Path(local) / file).read_bytes()
    else:
        with urllib.request.urlopen(f"https://static.crates.io/crates/symphonia-{name}/{file}") as r:
            data = r.read()
    if hashlib.sha256(data).hexdigest() != CRATES[name]:
        sys.exit(f"{file}: wrong SHA-256")
    return data


def replace(text, old, new, what):
    if old not in text:
        sys.exit(f"{what}: text to replace not found")
    return text.replace(old, new)


def replace_fn(text, start, new, what):
    """Replace a top-level function, from `start` to the brace that closes it."""
    a = text.find(start)
    b = text.find("\n}\n", a)
    if a < 0 or b < 0:
        sys.exit(f"{what}: function not found")
    return text[:a] + new + text[b + 3:]


def port_manifest(text):
    # sections that only matter upstream
    text = re.sub(r"(?m)^\[(dev-dependencies|lints)[^\]]*\]\n(?:(?!\[).*\n?)*", "", text)
    text = re.sub(r"(?m)^\[dependencies\.regex-lite\]\n(?:(?!\[).*\n?)*", "", text)
    text = re.sub(r"(?m)^(\[dependencies\.symphonia-([a-z0-9-]+)\]\n)", r'\1path = "../\2"\n', text)
    text = re.sub(r"(?m)^(\[dependencies\.lazy_static\]\n)", r'\1features = ["spin_no_std"]\n', text)
    text = re.sub(r"(?m)^(\[dependencies\.(?:encoding_rs|num-complex|num-traits)\]\n)(?!default-features)",
                  r"\1default-features = false\n", text)
    # AIFF is not read, and only it needs the crate `extended`
    text = re.sub(r"(?m)^\[dependencies\.extended\]\n(?:(?!\[).*\n?)*", "", text)
    text = re.sub(r'(?m)^aiff = .*\n|^    "aiff",\n', "", text)
    # SIMD needs rustfft, which would only add an entry to every lock file
    text = re.sub(r"(?m)^\[dependencies\.rustfft\]\n(?:(?!\[).*\n?)*", "", text)
    text = re.sub(r"(?m)^opt-simd[a-z-]* = (\[\n(?:    .*\n)*\]|\[.*\])\n", "", text)
    return text.rstrip() + MANIFEST_END


def drop_tests(text):
    """Remove `#[cfg(test)] mod ... { }` blocks: they need std and upstream's dev-dependencies."""
    return re.sub(r"(?ms)^( *)#\[cfg\(test\)\]\n\1mod \w+ \{\n.*?^\1\}\n", "", text)


def port_source(path, text):
    text = drop_tests(text)
    # the prelude of `std` goes behind the inner attributes and docs of the file and of every inline module
    lines = text.split("\n")
    i = 0
    in_attr = False
    while i < len(lines):
        s = lines[i].strip()
        if in_attr:
            in_attr = not s.endswith("]")
        elif s.startswith("#!["):
            in_attr = not s.endswith("]")
        elif s and not (s.startswith("//") and not re.match(r"///(?!/)", s)):
            break
        i += 1
    head, body = "\n".join(lines[:i]), "\n".join(lines[i:])
    body = re.sub(r"(?m)^( *)((?:pub(?:\(\w+\))? )?mod \w+ \{\n(?:\s*//!.*\n)*)",
                  lambda m: m[1] + m[2] + "".join(f"{m[1]}    {x}\n" for x in PRELUDE.splitlines()), body)
    if path == "src/lib.rs":
        head = "#![no_std]\n" + head
        body = "extern crate c3std as std;\n" + PRELUDE + body
    else:
        body = PRELUDE + body
    return head.rstrip("\n") + "\n\n" + body


def port_special(name, path, text):
    where = f"{name}/{path}"
    if where == "core/src/io/mod.rs":
        a = text.find("impl MediaSource for std::fs::File {")
        b = text.find("\n}\n", a)
        if a < 0:
            sys.exit(f"{where}: File impl not found")
        text = text[:a] + text[b + 4:]
    if where.endswith("/vorbis.rs") and name == "format-ogg" or where == "codec-vorbis/src/codebook.rs":
        text = replace_fn(text, "fn lookup1_values", LOOKUP1, where)
    if where == "metadata/src/utils/std_tag.rs":
        text = replace_fn(text, "pub fn parse_id3v2_genre", GENRE, where)
        text = replace_fn(text, "fn parse_m_of_n", M_OF_N, where)
    for file, old, new in FIXES:
        if file == where:
            text = replace(text, old, new, where)
    return text


def main():
    local = sys.argv[1] if len(sys.argv) > 1 else None
    for name in CRATES:
        out = HERE / name
        shutil.rmtree(out, ignore_errors=True)
        prefix = f"symphonia-{name}-{VERSION}/"
        with tarfile.open(fileobj=io.BytesIO(fetch(name, local))) as tar:
            for m in tar.getmembers():
                path = m.name.removeprefix(prefix)
                if not m.isfile() or not (path in ("Cargo.toml", "LICENSE") or path.startswith("src/")):
                    continue
                if path.startswith("src/aiff/"):
                    continue
                data = tar.extractfile(m).read()
                if path == "Cargo.toml":
                    data = port_manifest(data.decode()).encode()
                elif path.endswith(".rs"):
                    data = port_source(path, port_special(name, path, data.decode())).encode()
                target = out / path
                target.parent.mkdir(parents=True, exist_ok=True)
                target.write_bytes(data)
        print(f"{name}: done")


if __name__ == "__main__":
    main()
