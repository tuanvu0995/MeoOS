//! CRC-32 as zip and gzip use it, four bytes at a time.

const fn tables() -> [[u32; 256]; 4] {
    let mut t = [[0u32; 256]; 4];
    let mut i = 0;
    while i < 256 {
        let mut c = i as u32;
        let mut k = 0;
        while k < 8 {
            c = if c & 1 != 0 { 0xEDB8_8320 ^ (c >> 1) } else { c >> 1 };
            k += 1;
        }
        t[0][i] = c;
        i += 1;
    }
    let mut i = 0;
    while i < 256 {
        t[1][i] = (t[0][i] >> 8) ^ t[0][(t[0][i] & 255) as usize];
        t[2][i] = (t[1][i] >> 8) ^ t[0][(t[1][i] & 255) as usize];
        t[3][i] = (t[2][i] >> 8) ^ t[0][(t[2][i] & 255) as usize];
        i += 1;
    }
    t
}

static T: [[u32; 256]; 4] = tables();

#[derive(Clone, Copy)]
pub struct Crc(u32);

impl Crc {
    pub const fn new() -> Self {
        Crc(!0)
    }

    pub fn update(&mut self, data: &[u8]) {
        let mut c = self.0;
        let mut words = data.chunks_exact(4);
        for w in &mut words {
            c ^= u32::from_le_bytes([w[0], w[1], w[2], w[3]]);
            c = T[3][(c & 255) as usize]
                ^ T[2][(c >> 8 & 255) as usize]
                ^ T[1][(c >> 16 & 255) as usize]
                ^ T[0][(c >> 24) as usize];
        }
        for &b in words.remainder() {
            c = T[0][((c ^ b as u32) & 255) as usize] ^ (c >> 8);
        }
        self.0 = c;
    }

    pub fn value(&self) -> u32 {
        !self.0
    }
}
