//! Exact decimal numbers for the bill: a signed count of 10^-12 steps in an `i128`, no floating point.
//!
//! Every result is kept to 12 places; what falls beyond them is rounded half away from zero (division,
//! multiplication, numbers typed with more places). Square roots are rounded to the nearest step. A number must
//! stay below 10^24 in size, or the operation fails with `MathError::TooLarge`. docs/apps/calculator.md, "Numbers".

use alloc::string::String;

/// Places kept after the point.
pub const PLACES: u32 = 12;
/// 10^PLACES: the raw value of 1.
pub const SCALE: i128 = 1_000_000_000_000;
/// The raw size no value reaches: 10^24 in whole numbers.
const LIMIT: u128 = 1_000_000_000_000_000_000_000_000_000_000_000_000;

/// Why an operation has no result.
#[derive(Clone, Copy, PartialEq, Eq, Debug)]
pub enum MathError {
    DivideByZero,
    TooLarge,
    NegativeRoot,
    FractionPower,
}

impl MathError {
    /// The sentence shown under the line.
    pub fn message(self) -> &'static str {
        match self {
            MathError::DivideByZero => "Cannot divide by zero.",
            MathError::TooLarge => "The number is too large.",
            MathError::NegativeRoot => "Cannot take the square root of a negative number.",
            MathError::FractionPower => "The power must be a whole number.",
        }
    }
}

pub type Result = core::result::Result<Dec, MathError>;

#[derive(Clone, Copy, PartialEq, Eq, PartialOrd, Ord, Debug, Default)]
pub struct Dec(i128);

const MASK: u128 = u64::MAX as u128;

/// The full 256-bit product of `a` and `b`, as (high, low) halves.
fn mul_wide(a: u128, b: u128) -> (u128, u128) {
    let (a1, a0) = (a >> 64, a & MASK);
    let (b1, b0) = (b >> 64, b & MASK);
    let (p00, p01, p10, p11) = (a0 * b0, a0 * b1, a1 * b0, a1 * b1);
    let mid = (p00 >> 64) + (p01 & MASK) + (p10 & MASK);
    ((p11 + (p01 >> 64) + (p10 >> 64) + (mid >> 64)), (p00 & MASK) | (mid << 64))
}

/// (high, low) / d rounded half up, or None if the quotient does not fit 128 bits. `d` is not 0.
fn div_round(hi: u128, lo: u128, d: u128) -> Option<u128> {
    if hi >= d {
        return None;
    }
    let (mut r, mut q) = (hi, 0u128);
    for i in (0..128).rev() {
        let carry = r >> 127;
        r = (r << 1) | ((lo >> i) & 1);
        q <<= 1;
        if carry == 1 || r >= d {
            r = r.wrapping_sub(d);
            q |= 1;
        }
    }
    // r < d: round up when r >= d / 2, without overflow
    if r >= d - r {
        q = q.checked_add(1)?;
    }
    Some(q)
}

impl Dec {
    pub const ZERO: Dec = Dec(0);
    pub const ONE: Dec = Dec(SCALE);

    /// From a raw count of 10^-12 steps, if it is inside the limit.
    fn checked(raw: i128) -> Result {
        if raw.unsigned_abs() < LIMIT {
            Ok(Dec(raw))
        } else {
            Err(MathError::TooLarge)
        }
    }

    /// From a sign and a size in steps.
    fn signed(negative: bool, size: u128) -> Result {
        if size >= LIMIT {
            return Err(MathError::TooLarge);
        }
        Ok(Dec(if negative { -(size as i128) } else { size as i128 }))
    }

    /// The raw count of 10^-12 steps.
    #[allow(dead_code)] // read by the host tests
    pub fn raw(self) -> i128 {
        self.0
    }

    pub fn is_zero(self) -> bool {
        self.0 == 0
    }

    pub fn add(self, o: Dec) -> Result {
        Dec::checked(self.0.checked_add(o.0).ok_or(MathError::TooLarge)?)
    }

    pub fn sub(self, o: Dec) -> Result {
        Dec::checked(self.0.checked_sub(o.0).ok_or(MathError::TooLarge)?)
    }

    pub fn neg(self) -> Dec {
        Dec(-self.0)
    }

    pub fn abs(self) -> Dec {
        Dec(self.0.abs())
    }

    pub fn mul(self, o: Dec) -> Result {
        let (hi, lo) = mul_wide(self.0.unsigned_abs(), o.0.unsigned_abs());
        let size = div_round(hi, lo, SCALE as u128).ok_or(MathError::TooLarge)?;
        Dec::signed((self.0 < 0) != (o.0 < 0), size)
    }

    pub fn div(self, o: Dec) -> Result {
        if o.0 == 0 {
            return Err(MathError::DivideByZero);
        }
        let (hi, lo) = mul_wide(self.0.unsigned_abs(), SCALE as u128);
        let size = div_round(hi, lo, o.0.unsigned_abs()).ok_or(MathError::TooLarge)?;
        Dec::signed((self.0 < 0) != (o.0 < 0), size)
    }

    /// The smallest whole number not below this one.
    pub fn ceil(self) -> Result {
        let rem = self.0 % SCALE;
        if rem == 0 {
            return Ok(self);
        }
        // `%` keeps the sign of the dividend: a negative number goes up by dropping its part
        Dec::checked(if rem > 0 { self.0 - rem + SCALE } else { self.0 - rem })
    }

    /// The square root, to the nearest 10^-12.
    pub fn sqrt(self) -> Result {
        if self.0 < 0 {
            return Err(MathError::NegativeRoot);
        }
        // the root of raw * 10^12, in steps; below 10^24, so 80 bits are enough
        let n = mul_wide(self.0 as u128, SCALE as u128);
        let mut r: u128 = 0;
        for bit in (0..80).rev() {
            let t = r | (1u128 << bit);
            if mul_wide(t, t) <= n {
                r = t;
            }
        }
        // round up when n - r^2 > r, that is when (r + 1/2)^2 < n
        // n - r^2 is below 2r + 1 < 2^81: the low halves give it exactly
        let rest = n.1.wrapping_sub(mul_wide(r, r).1);
        if rest > r {
            r += 1;
        }
        Dec::signed(false, r)
    }

    /// `self` to the power `p`, which must be a whole number. 0^0 is 1. A negative power is 1 / self^-p; when
    /// self^-p is so small that it rounds to 0, the result is too large.
    pub fn pow(self, p: Dec) -> Result {
        if p.0 % SCALE != 0 {
            return Err(MathError::FractionPower);
        }
        let k = (p.0 / SCALE).unsigned_abs();
        if p.0 >= 0 {
            return self.pow_whole(k);
        }
        match self.pow_whole(k) {
            // so large that its reciprocal rounds to 0
            Err(MathError::TooLarge) => Ok(Dec::ZERO),
            Err(e) => Err(e),
            Ok(d) if d.is_zero() && !self.is_zero() => Err(MathError::TooLarge),
            Ok(d) => Dec::ONE.div(d),
        }
    }

    fn pow_whole(self, mut k: u128) -> Result {
        let (mut result, mut base) = (Dec::ONE, self);
        while k > 0 {
            if k & 1 == 1 {
                result = result.mul(base)?;
            }
            k >>= 1;
            if k > 0 {
                base = base.mul(base)?;
            }
        }
        Ok(result)
    }

    /// Reads a number of digits with at most one point: "12", "0.5", ".5", "3.". Places past the 12th are
    /// rounded half up. None if it is not such a number; Err if it is too large.
    pub fn parse(s: &str) -> Option<Result> {
        let (int, frac) = match s.split_once('.') {
            Some((i, f)) => (i, f),
            None => (s, ""),
        };
        if (int.is_empty() && frac.is_empty()) || !int.bytes().chain(frac.bytes()).all(|b| b.is_ascii_digit()) {
            return None;
        }
        let mut raw: u128 = 0;
        for b in int.bytes() {
            raw = match raw.checked_mul(10).and_then(|r| r.checked_add(u128::from(b - b'0') * SCALE as u128)) {
                Some(r) if r < LIMIT => r,
                _ => return Some(Err(MathError::TooLarge)),
            };
        }
        let mut step = SCALE as u128;
        let mut digits = frac.bytes();
        for b in digits.by_ref().take(PLACES as usize) {
            step /= 10;
            raw += u128::from(b - b'0') * step;
        }
        if digits.next().is_some_and(|b| b >= b'5') {
            raw += 1;
        }
        Some(Dec::signed(false, raw))
    }

    /// Rounded half away from zero to two places, with thousands separators: "1,250,000.00", "-3.50". A value
    /// that rounds to zero is "0.00".
    pub fn money(self) -> String {
        self.places2(true)
    }

    /// As `money`, without separators: the form of a CSV file.
    pub fn plain(self) -> String {
        self.places2(false)
    }

    fn places2(self, separators: bool) -> String {
        let step = (SCALE / 100) as u128;
        let size = self.0.unsigned_abs();
        let cents = size / step + u128::from(size % step >= step / 2);
        let whole = cents / 100;
        let mut digits = [0u8; 40];
        let mut n = 0;
        let mut w = whole;
        loop {
            digits[n] = b'0' + (w % 10) as u8;
            n += 1;
            w /= 10;
            if w == 0 {
                break;
            }
        }
        let mut out = String::new();
        if self.0 < 0 && cents != 0 {
            out.push('-');
        }
        for i in (0..n).rev() {
            out.push(digits[i] as char);
            if separators && i > 0 && i % 3 == 0 {
                out.push(',');
            }
        }
        out.push('.');
        out.push((b'0' + (cents % 100 / 10) as u8) as char);
        out.push((b'0' + (cents % 10) as u8) as char);
        out
    }
}
