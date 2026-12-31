//! Tests of the private parts; the public interface is tested in `tests/`.

use crate::crc::Crc;
use crate::time::{from_dos, to_dos};

#[test]
fn crc32_known_values() {
    let mut c = Crc::new();
    assert_eq!(c.value(), 0);
    c.update(b"1234");
    c.update(b"56789");
    assert_eq!(c.value(), 0xCBF4_3926);
}

#[test]
fn dos_time() {
    assert_eq!(from_dos(0, 0), None);
    assert_eq!(from_dos(13 << 5 | 1, 0), None);
    for t in [315_532_800, 951_782_400, 951_868_800, 1_709_164_800, 1_798_103_404, 4_107_542_400, 4_354_819_198] {
        let (date, time) = to_dos(t);
        assert_eq!(from_dos(date, time), Some(t));
    }
    // 2024-02-29 12:34:56
    assert_eq!(to_dos(1_709_210_096), (44 << 9 | 2 << 5 | 29, 12 << 11 | 34 << 5 | 28));
    // outside the range of the format
    assert_eq!(from_dos(to_dos(-5).0, to_dos(-5).1), Some(315_532_800));
    assert_eq!(from_dos(to_dos(i64::MAX).0, to_dos(i64::MAX).1), Some(4_354_819_198));
}
