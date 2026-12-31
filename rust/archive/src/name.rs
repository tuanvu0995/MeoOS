//! Names inside archives: decoding them, and refusing the ones that must not reach a file system.

use alloc::format;
use alloc::string::String;
use alloc::vec::Vec;

/// The longest file name and path accepted, in bytes: those of MeoOS (`VNAME_MAX - 1`, `VPATH_MAX - 1`).
pub const MAX_NAME: usize = 255;
pub const MAX_PATH: usize = 1023;
/// The deepest nesting of folders accepted. File systems remove trees recursively, on small stacks.
pub const MAX_DEPTH: usize = 100;

/// Why an entry is not extracted.
#[derive(Clone, Copy, Debug, PartialEq, Eq)]
pub enum Unsafe {
    /// The path starts at the root, goes up with `..`, or names nothing.
    Outside,
    /// A backslash or a control character, which other programs may read as something else.
    Character,
    /// A name or path that is too long, or nested too deep.
    TooLong,
    /// A link, a device or another special file.
    Special,
    /// An earlier entry has the same name, or uses it as the other kind (file and folder).
    Duplicate,
}

/// The path of an entry relative to the destination, as clean components joined with `/`.
/// `./` prefixes, double slashes and a trailing slash are dropped.
pub fn safe_path(raw: &str, max_name: usize) -> Result<String, Unsafe> {
    if raw.starts_with('/') {
        return Err(Unsafe::Outside);
    }
    if raw.chars().any(|c| c == '\\' || c.is_control()) {
        return Err(Unsafe::Character);
    }
    let mut out = String::new();
    let mut depth = 0;
    for part in raw.split('/').filter(|p| !p.is_empty() && *p != ".") {
        if part == ".." {
            return Err(Unsafe::Outside);
        }
        depth += 1;
        if part.len() > max_name.min(MAX_NAME) || out.len() + part.len() + 1 > MAX_PATH || depth > MAX_DEPTH {
            return Err(Unsafe::TooLong);
        }
        if !out.is_empty() {
            out.push('/');
        }
        out.push_str(part);
    }
    if out.is_empty() {
        return Err(Unsafe::Outside);
    }
    Ok(out)
}

/// `dir` and `name` as one path.
pub fn join(dir: &str, name: &str) -> String {
    let sep = if dir.is_empty() || dir.ends_with('/') { "" } else { "/" };
    format!("{dir}{sep}{name}")
}

/// The n-th alternative for a name that is taken: `a 2.txt`, `a 3.txt`, and for a folder `a.b 2`. The result has
/// at most `max_name` bytes.
pub fn numbered(name: &str, n: u32, is_dir: bool, max_name: usize) -> String {
    let stem = match archive_stem(name) {
        _ if is_dir => name,
        Some(stem) => stem,
        None => match name.rfind('.') {
            Some(i) if i > 0 => &name[..i],
            _ => name,
        },
    };
    let end = format!(" {n}{}", &name[stem.len()..]);
    format!("{}{end}", cut(stem, max_name.saturating_sub(end.len())))
}

/// The start of `text`, at most `max` bytes long, ending between two characters.
pub(crate) fn cut(text: &str, max: usize) -> &str {
    let mut end = max.min(text.len());
    while !text.is_char_boundary(end) {
        end -= 1;
    }
    &text[..end]
}

/// The name of an archive without its archive extension (`src.tar.gz` gives `src`), or `None` for other files.
pub fn archive_stem(name: &str) -> Option<&str> {
    let end = [".tar.gz", ".tgz", ".tar", ".zip", ".gz"].iter().find(|e| has_extension(name, e))?;
    Some(&name[..name.len() - end.len()])
}

/// True when `name` ends with `extension` in any case and has something in front of it.
pub(crate) fn has_extension(name: &str, extension: &str) -> bool {
    let cut = name.len().saturating_sub(extension.len());
    cut > 0 && name.is_char_boundary(cut) && name[cut..].eq_ignore_ascii_case(extension)
}

/// The upper half of code page 437, which old zip files use for names.
const CP437: &str = "ÇüéâäàåçêëèïîìÄÅÉæÆôöòûùÿÖÜ¢£¥₧ƒáíóúñÑªº¿⌐¬½¼¡«»░▒▓│┤╡╢╖╕╣║╗╝╜╛┐└┴┬├─┼╞╟╚╔╩╦╠═╬╧╨╤╥╙╘╒╓╫╪┘┌█▄▌▐▀\
αßΓπΣσµτΦΘΩδ∞φε∩≡±≥≤⌠⌡÷≈°∙·√ⁿ²■\u{a0}";

/// A name as text: UTF-8 when it is valid UTF-8, else code page 437.
pub(crate) fn decode(raw: &[u8]) -> String {
    if let Ok(s) = core::str::from_utf8(raw) {
        return String::from(s);
    }
    let high: Vec<char> = CP437.chars().collect();
    raw.iter().map(|&b| if b < 128 { b as char } else { high[b as usize - 128] }).collect()
}
