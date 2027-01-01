// Host test wrapper for how sizes are written (run by tools/test-input.sh).
extern crate alloc;
#[path = "../sdk/rust/meokit/src/size.rs"]
mod size;
use size::short;

const K: u64 = 1 << 10;
const M: u64 = 1 << 20;
const G: u64 = 1 << 30;

#[test]
fn bytes_below_one_k() {
    assert_eq!(short(0), "0B");
    assert_eq!(short(12), "12B");
    assert_eq!(short(K - 1), "1023B");
}

#[test]
fn one_decimal_below_100_none_from_100() {
    for (unit, letter) in [(K, 'K'), (M, 'M'), (G, 'G')] {
        assert_eq!(short(unit), format!("1.0{}", letter));
        assert_eq!(short(100 * unit - 1), format!("99.9{}", letter));
        assert_eq!(short(100 * unit), format!("100{}", letter));
        assert_eq!(short(101 * unit - 1), format!("100{}", letter));
    }
    assert_eq!(short(4 * K + 103), "4.1K");
}

#[test]
fn a_unit_starts_when_it_is_full() {
    assert_eq!(short(920 * K), "920K");
    assert_eq!(short(M - 1), "1023K");
    assert_eq!(short(M), "1.0M");
    assert_eq!(short(G - 1), "1023M");
    assert_eq!(short(5000 * G), "5000G");
}
