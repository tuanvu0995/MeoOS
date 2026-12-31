//! The values of awk (a number, a string, or text from the input, which is both) and how numbers are written.

use alloc::format;
use alloc::rc::Rc;
use alloc::string::String;
use alloc::vec::Vec;
use core::cmp::Ordering;

#[derive(Clone, Default)]
pub enum Value {
    #[default]
    Unset,
    Num(f64),
    Str(Rc<[u8]>),
    /// Text from a field, a line or the command line: compared as a number when it looks like one.
    Input(Rc<[u8]>),
}

/// The number at the start of `text` and how many bytes it takes; (0, 0) if there is none.
pub fn number_prefix(text: &[u8]) -> (f64, usize) {
    let digits = |mut at: usize| {
        while text.get(at).is_some_and(u8::is_ascii_digit) {
            at += 1;
        }
        at
    };
    let sign = usize::from(matches!(text.first(), Some(b'+' | b'-')));
    let mut end = digits(sign);
    let mut any = end > sign;
    if text.get(end) == Some(&b'.') {
        let after = digits(end + 1);
        any |= after > end + 1;
        end = after;
    }
    if !any {
        return (0.0, 0);
    }
    if matches!(text.get(end), Some(b'e' | b'E')) {
        let at = end + 1 + usize::from(matches!(text.get(end + 1), Some(b'+' | b'-')));
        if digits(at) > at {
            end = digits(at);
        }
    }
    let value = core::str::from_utf8(&text[..end]).ok().and_then(|s| s.parse().ok()).unwrap_or(0.0);
    (value, end)
}

fn leading_blanks(text: &[u8]) -> usize {
    text.iter().take_while(|b| b.is_ascii_whitespace()).count()
}

/// The number if all of `text`, apart from blanks around it, is one.
fn whole_number(text: &[u8]) -> Option<f64> {
    let rest = &text[leading_blanks(text)..];
    let (value, length) = number_prefix(rest);
    (length > 0 && rest[length..].iter().all(u8::is_ascii_whitespace)).then_some(value)
}

pub fn integral(x: f64) -> bool {
    x.is_finite() && libm::trunc(x) == x
}

/// A number as text: integers in full, others by `format` (CONVFMT or OFMT).
pub fn number_text(x: f64, format: &[u8]) -> Vec<u8> {
    if integral(x) {
        if x.abs() < 9e18 {
            return format!("{}", x as i64).into_bytes();
        }
        return format!("{x:.0}").into_bytes();
    }
    crate::format::format(format, &[Value::Num(x)], b"%.6g").unwrap_or_default()
}

/// `%g` of C.
pub fn general(x: f64, precision: usize, keep_zeros: bool) -> String {
    if !x.is_finite() {
        return special(x);
    }
    let precision = precision.clamp(1, 100);
    let scientific = format!("{:.*e}", precision - 1, x);
    let (mantissa, exponent) = scientific.split_once('e').unwrap_or((&scientific, "0"));
    let exponent: i32 = exponent.parse().unwrap_or(0);
    let trim = |s: &str| -> String {
        let s = if !keep_zeros && s.contains('.') { s.trim_end_matches('0').trim_end_matches('.') } else { s };
        String::from(s)
    };
    if exponent < -4 || exponent >= precision as i32 {
        let sign = if exponent < 0 { '-' } else { '+' };
        format!("{}e{sign}{:02}", trim(mantissa), exponent.unsigned_abs())
    } else {
        trim(&format!("{:.*}", (precision as i32 - 1 - exponent).max(0) as usize, x))
    }
}

pub fn special(x: f64) -> String {
    String::from(if x.is_nan() { "nan" } else if x < 0.0 { "-inf" } else { "inf" })
}

impl Value {
    pub fn text(s: &[u8]) -> Value {
        Value::Str(s.into())
    }

    pub fn input(s: &[u8]) -> Value {
        Value::Input(s.into())
    }

    pub fn number(&self) -> f64 {
        match self {
            Value::Unset => 0.0,
            Value::Num(n) => *n,
            Value::Str(s) | Value::Input(s) => number_prefix(&s[leading_blanks(s)..]).0,
        }
    }

    pub fn string(&self, format: &[u8]) -> Rc<[u8]> {
        match self {
            Value::Unset => [].into(),
            Value::Num(n) => number_text(*n, format).into(),
            Value::Str(s) | Value::Input(s) => s.clone(),
        }
    }

    pub fn truth(&self) -> bool {
        match self {
            Value::Unset => false,
            Value::Num(n) => *n != 0.0,
            Value::Str(s) => !s.is_empty(),
            Value::Input(s) => whole_number(s).map_or(!s.is_empty(), |n| n != 0.0),
        }
    }

    /// The value as a number if it is to be compared as one.
    fn numeric(&self) -> Option<f64> {
        match self {
            Value::Unset => Some(0.0),
            Value::Num(n) => Some(*n),
            Value::Str(_) => None,
            Value::Input(s) => whole_number(s),
        }
    }

    /// `None` when a number is not a number (NaN), so that no comparison holds.
    pub fn compare(&self, other: &Value, format: &[u8]) -> Option<Ordering> {
        // an unset value equals the empty string as well as 0
        let unset_text = matches!(self, Value::Unset) && other.numeric().is_none()
            || matches!(other, Value::Unset) && self.numeric().is_none();
        match (self.numeric(), other.numeric()) {
            (Some(a), Some(b)) if !unset_text => a.partial_cmp(&b),
            _ => Some(self.string(format).cmp(&other.string(format))),
        }
    }
}
