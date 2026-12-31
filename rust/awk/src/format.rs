//! `printf` and `sprintf`: `%d %i %o %x %X %u %c %s %e %E %f %F %g %G %%` with the flags, a width and a precision,
//! either of which may be `*`.

use crate::value::{general, integral, special, Value};
use alloc::format;
use alloc::string::String;
use alloc::vec::Vec;
use posixre::char_at;

/// The widest field and the longest precision.
const MAX_WIDTH: usize = 1 << 20;

#[derive(Default)]
struct Spec {
    left: bool,
    plus: bool,
    space: bool,
    alternate: bool,
    zero: bool,
    width: usize,
    precision: Option<usize>,
}

impl Spec {
    /// `body` with its sign or prefix, filled to the width.
    fn pad(&self, out: &mut Vec<u8>, prefix: &str, body: &[u8], number: bool) {
        let characters = prefix.len() + characters(body);
        let fill = self.width.saturating_sub(characters);
        let zeros = self.zero && number && !self.left;
        if !self.left && !zeros {
            out.resize(out.len() + fill, b' ');
        }
        out.extend_from_slice(prefix.as_bytes());
        if zeros {
            out.resize(out.len() + fill, b'0');
        }
        out.extend_from_slice(body);
        if self.left {
            out.resize(out.len() + fill, b' ');
        }
    }

    fn sign(&self, negative: bool) -> &'static str {
        match () {
            _ if negative => "-",
            _ if self.plus => "+",
            _ if self.space => " ",
            _ => "",
        }
    }
}

pub fn characters(text: &[u8]) -> usize {
    let (mut at, mut n) = (0, 0);
    while let Some((_, length)) = char_at(text, at) {
        at += length;
        n += 1;
    }
    n
}

/// The bytes the first `n` characters take.
pub fn prefix_bytes(text: &[u8], n: usize) -> usize {
    let mut at = 0;
    for _ in 0..n {
        let Some((_, length)) = char_at(text, at) else { break };
        at += length;
    }
    at
}

/// `convert` writes numbers given to `%s`.
pub fn format(template: &[u8], args: &[Value], convert: &[u8]) -> Result<Vec<u8>, String> {
    let mut out = Vec::new();
    let mut args = args.iter();
    let mut next = || args.next().ok_or_else(|| String::from("not enough arguments for the format"));
    let mut i = 0;
    while i < template.len() {
        let b = template[i];
        i += 1;
        if b != b'%' {
            out.push(b);
            continue;
        }
        let start = i - 1;
        let mut spec = Spec::default();
        while let Some(&flag) = template.get(i) {
            match flag {
                b'-' => spec.left = true,
                b'+' => spec.plus = true,
                b' ' => spec.space = true,
                b'#' => spec.alternate = true,
                b'0' => spec.zero = true,
                _ => break,
            }
            i += 1;
        }
        for part in 0..2 {
            if part == 1 {
                if template.get(i) != Some(&b'.') {
                    break;
                }
                i += 1;
                spec.precision = Some(0);
            }
            let mut n = 0usize;
            if template.get(i) == Some(&b'*') {
                i += 1;
                let given = next()?.number();
                if given < 0.0 {
                    if part == 1 {
                        spec.precision = None;
                        continue;
                    }
                    spec.left = true;
                }
                n = given.abs() as usize;
            } else {
                while let Some(d @ b'0'..=b'9') = template.get(i) {
                    n = n.saturating_mul(10).saturating_add(usize::from(d - b'0'));
                    i += 1;
                }
            }
            let n = n.min(MAX_WIDTH);
            if part == 0 {
                spec.width = n;
            } else {
                spec.precision = Some(n);
            }
        }
        while matches!(template.get(i), Some(b'l' | b'h')) {
            i += 1;
        }
        let Some(&conversion) = template.get(i) else {
            out.extend_from_slice(&template[start..]);
            break;
        };
        i += 1;
        match conversion {
            b'%' => out.push(b'%'),
            b's' => {
                let text = next()?.string(convert);
                let end = spec.precision.map_or(text.len(), |p| prefix_bytes(&text, p));
                spec.pad(&mut out, "", &text[..end], false);
            }
            b'c' => {
                let value = next()?;
                let one: Vec<u8> = match value {
                    Value::Num(n) => {
                        let c = char::from_u32(*n as u32).unwrap_or('?');
                        c.encode_utf8(&mut [0; 4]).as_bytes().into()
                    }
                    other => {
                        let text = other.string(convert);
                        text[..prefix_bytes(&text, 1)].into()
                    }
                };
                spec.pad(&mut out, "", &one, false);
            }
            b'd' | b'i' | b'o' | b'x' | b'X' | b'u' => {
                let x = next()?.number();
                if !x.is_finite() {
                    spec.pad(&mut out, "", special(x).as_bytes(), false);
                    continue;
                }
                let x = libm::trunc(x);
                let magnitude = x.abs();
                let mut digits = if magnitude < 1.8e19 {
                    let n = magnitude as u64;
                    match conversion {
                        b'o' => format!("{n:o}"),
                        b'x' => format!("{n:x}"),
                        b'X' => format!("{n:X}"),
                        _ => format!("{n}"),
                    }
                } else {
                    format!("{magnitude:.0}")
                };
                if let Some(p) = spec.precision {
                    spec.zero = false;
                    while digits.len() < p {
                        digits.insert(0, '0');
                    }
                }
                let negative = x < 0.0 && integral(x);
                let prefix = match conversion {
                    b'd' | b'i' => spec.sign(negative),
                    b'x' if spec.alternate && x != 0.0 => "0x",
                    b'X' if spec.alternate && x != 0.0 => "0X",
                    b'o' if spec.alternate && !digits.starts_with('0') => "0",
                    _ if negative => "-",
                    _ => "",
                };
                spec.pad(&mut out, prefix, digits.as_bytes(), true);
            }
            b'e' | b'E' | b'f' | b'F' | b'g' | b'G' => {
                let x = next()?.number();
                let precision = spec.precision.unwrap_or(6).min(100);
                let negative = x.is_sign_negative() && !x.is_nan();
                let magnitude = x.abs();
                let mut body = if !x.is_finite() {
                    spec.zero = false;
                    special(magnitude)
                } else {
                    match conversion {
                        b'f' | b'F' => format!("{magnitude:.precision$}"),
                        b'g' | b'G' => general(magnitude, precision, spec.alternate),
                        _ => {
                            let s = format!("{magnitude:.precision$e}");
                            let (mantissa, exponent) = s.split_once('e').unwrap_or((&s, "0"));
                            let exponent: i32 = exponent.parse().unwrap_or(0);
                            let sign = if exponent < 0 { '-' } else { '+' };
                            format!("{mantissa}e{sign}{:02}", exponent.unsigned_abs())
                        }
                    }
                };
                if conversion.is_ascii_uppercase() {
                    body.make_ascii_uppercase();
                }
                spec.pad(&mut out, spec.sign(negative), body.as_bytes(), true);
            }
            _ => out.extend_from_slice(&template[start..i]),
        }
    }
    Ok(out)
}
