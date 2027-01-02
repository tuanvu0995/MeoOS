//! The Voice Recorder's logic without its window: names of recordings, the list, rename and delete rules,
//! when to write the header and when to stop, and the arithmetic of playing and seeking
//! (docs/system/audio-design.md, "Voice Recorder"). No file access, no sound and no clock in here: the app passes
//! in what it read and does what it is told, so all of this is tested on the host (`tools/audio-test.sh`).

use crate::wav;
use alloc::format;
use alloc::string::String;
use alloc::vec::Vec;

/// The folder inside the user's home that holds the recordings.
pub const FOLDER: &str = "Recordings";
/// Recording stops when the disk has less than this free.
pub const MIN_FREE_BYTES: u64 = 10 * 1024 * 1024;
/// Longest name a recording can be given, in bytes, without ".wav".
pub const NAME_MAX: usize = 48;
/// How far the skip buttons move, in milliseconds.
pub const SKIP_MS: u64 = 5000;

/// A date and time of day, local time.
#[derive(Clone, Copy, PartialEq, Eq, PartialOrd, Ord, Debug)]
pub struct DateTime {
    pub year: u32,
    pub month: u32,
    pub day: u32,
    pub hour: u32,
    pub minute: u32,
}

impl DateTime {
    /// From seconds since 1970 (UTC) and the time zone's offset in minutes.
    pub fn from_unix(seconds: u32, offset_minutes: i32) -> DateTime {
        let local = seconds as i64 + offset_minutes as i64 * 60;
        let days = local.div_euclid(86_400);
        let secs = local.rem_euclid(86_400);
        // days since 1970-01-01 to a date of the Gregorian calendar, counting from 0000-03-01
        let z = days + 719_468;
        let era = z.div_euclid(146_097);
        let doe = z.rem_euclid(146_097);
        let yoe = (doe - doe / 1460 + doe / 36_524 - doe / 146_096) / 365;
        let doy = doe - (365 * yoe + yoe / 4 - yoe / 100);
        let mp = (5 * doy + 2) / 153;
        let day = doy - (153 * mp + 2) / 5 + 1;
        let month = if mp < 10 { mp + 3 } else { mp - 9 };
        let year = yoe + era * 400 + if month <= 2 { 1 } else { 0 };
        DateTime { year: year as u32, month: month as u32, day: day as u32, hour: (secs / 3600) as u32, minute: (secs % 3600 / 60) as u32 }
    }

    /// The date and time in a name made by [`new_name`], or None for any other name.
    pub fn from_name(name: &str) -> Option<DateTime> {
        let rest = name.strip_prefix("Recording ")?;
        let b = rest.as_bytes();
        if b.len() < 16 || b[4] != b'-' || b[7] != b'-' || b[10] != b' ' || b[13] != b'.' {
            return None;
        }
        let num = |from: usize, to: usize| -> Option<u32> {
            let mut v = 0u32;
            for c in &b[from..to] {
                if !c.is_ascii_digit() {
                    return None;
                }
                v = v * 10 + (c - b'0') as u32;
            }
            Some(v)
        };
        let d = DateTime { year: num(0, 4)?, month: num(5, 7)?, day: num(8, 10)?, hour: num(11, 13)?, minute: num(14, 16)? };
        ((1..=12).contains(&d.month) && (1..=31).contains(&d.day) && d.hour < 24 && d.minute < 60).then_some(d)
    }
}

/// The file name for a recording started at `at`: "Recording 2026-12-24 16.05.wav", or with " (2)", " (3)", ...
/// before ".wav" when `exists` says that name is taken.
pub fn new_name(at: DateTime, exists: impl Fn(&str) -> bool) -> String {
    let base = format!("Recording {:04}-{:02}-{:02} {:02}.{:02}", at.year, at.month, at.day, at.hour, at.minute);
    let first = format!("{}.wav", base);
    if !exists(&first) {
        return first;
    }
    let mut n = 2u32;
    loop {
        let name = format!("{} ({}).wav", base, n);
        if !exists(&name) {
            return name;
        }
        n += 1;
    }
}

/// A file found in the folder, as the app read it.
pub struct Found<'a> {
    pub file: &'a str,
    /// The start of the file: at least [`wav::PARSE_LEN`] bytes, or all of it.
    pub head: &'a [u8],
    pub size: u64,
}

/// One line of the list.
#[derive(Clone, PartialEq, Eq, Debug)]
pub struct Entry {
    /// The file name, with ".wav".
    pub file: String,
    /// What the list shows: the file name without ".wav".
    pub title: String,
    pub duration_ms: u64,
    /// When it was recorded, if the name still says so.
    pub date: Option<DateTime>,
}

fn title_of(file: &str) -> Option<&str> {
    let n = file.len();
    (n > 4 && file.as_bytes()[n - 4..].eq_ignore_ascii_case(b".wav") && file.is_char_boundary(n - 4)).then(|| &file[..n - 4])
}

/// The list of recordings: every ".wav" file that the player can play, newest first. Files whose name has
/// no date come after the dated ones, by name. Files that are not playable WAV files are left out.
pub fn list(found: &[Found]) -> Vec<Entry> {
    let mut out: Vec<Entry> = Vec::new();
    for f in found {
        let Some(title) = title_of(f.file) else { continue };
        let Ok(info) = wav::parse(f.head, f.size) else { continue };
        out.push(Entry { file: f.file.into(), title: title.into(), duration_ms: info.duration_ms(), date: DateTime::from_name(title) });
    }
    out.sort_by(|a, b| match (a.date, b.date) {
        (Some(x), Some(y)) => y.cmp(&x).then_with(|| b.title.cmp(&a.title)), // "(2)" was made after the first
        (Some(_), None) => core::cmp::Ordering::Less,
        (None, Some(_)) => core::cmp::Ordering::Greater,
        (None, None) => a.file.cmp(&b.file),
    });
    out
}

/// Why a name was refused.
#[derive(Clone, Copy, PartialEq, Eq, Debug)]
pub enum NameError {
    Empty,
    TooLong,
    /// A slash, a control character, or a dot at the start.
    BadCharacter,
    /// Another recording has that name.
    Exists,
}

/// The file name for a recording the user wants to call `wanted`: spaces at the ends are dropped and ".wav"
/// is added (once). `current` is the file's name now (renaming to the same name is fine and changes nothing).
pub fn rename_to(wanted: &str, current: &str, exists: impl Fn(&str) -> bool) -> Result<String, NameError> {
    let mut title = wanted.trim();
    if let Some(t) = title_of(title) {
        title = t.trim_end();
    }
    if title.is_empty() {
        return Err(NameError::Empty);
    }
    if title.len() > NAME_MAX {
        return Err(NameError::TooLong);
    }
    if title.starts_with('.') || title.chars().any(|c| c == '/' || c == '\\' || c.is_control()) {
        return Err(NameError::BadCharacter);
    }
    let file = format!("{}.wav", title);
    if file != current && exists(&file) {
        return Err(NameError::Exists);
    }
    Ok(file)
}

/// May the app delete (or rename) this entry of the folder? Only plain ".wav" file names: nothing with a
/// path in it, so a strange file name can never reach outside the Recordings folder.
pub fn is_recording_file(file: &str) -> bool {
    title_of(file).is_some() && !file.starts_with('.') && !file.chars().any(|c| c == '/' || c == '\\' || c.is_control())
}

/// Why a recording ended by itself.
#[derive(Clone, Copy, PartialEq, Eq, Debug)]
pub enum Stop {
    /// Less than [`MIN_FREE_BYTES`] are free on the disk.
    DiskFull,
    /// The file reached the largest size a WAV file can have.
    FileFull,
}

/// What the app does with a block of samples it just read from the microphone.
#[derive(Clone, Copy, PartialEq, Eq, Debug)]
pub struct Step {
    /// Append this many bytes of the block to the file (0 while paused, or when stopping).
    pub append: usize,
    /// Then write the header at the start of the file again.
    pub write_header: bool,
    /// Then stop the recording (and write the header a last time).
    pub stop: Option<Stop>,
}

/// A recording in progress.
pub struct Session {
    rec: wav::Recording,
    paused: bool,
}

impl Session {
    /// Start at `now_ms`. The app creates the file and writes [`Session::header`] first.
    pub fn new(spec: wav::Spec, now_ms: u64) -> Session {
        Session { rec: wav::Recording::new(spec, now_ms), paused: false }
    }

    pub fn header(&self) -> [u8; wav::HEADER_LEN] {
        self.rec.header()
    }

    /// While paused the microphone is still read (for the level meter) and nothing is appended.
    pub fn set_paused(&mut self, paused: bool) {
        self.paused = paused;
    }

    pub fn paused(&self) -> bool {
        self.paused
    }

    pub fn duration_ms(&self) -> u64 {
        self.rec.duration_ms()
    }

    /// A block of `bytes` bytes of samples arrived at `now_ms`, with `free_bytes` free on the disk.
    pub fn step(&mut self, bytes: usize, now_ms: u64, free_bytes: u64) -> Step {
        if free_bytes < MIN_FREE_BYTES {
            return Step { append: 0, write_header: false, stop: Some(Stop::DiskFull) };
        }
        if self.paused {
            return Step { append: 0, write_header: false, stop: None };
        }
        let append = self.rec.room(bytes);
        self.rec.appended(append);
        if append < bytes / 2 * 2 {
            return Step { append, write_header: false, stop: Some(Stop::FileFull) };
        }
        let write_header = self.rec.sync_due(now_ms);
        if write_header {
            self.rec.synced(now_ms);
        }
        Step { append, write_header, stop: None }
    }
}

/// Where a recording is being played, and where to read next.
pub struct Playback {
    info: wav::Info,
    frame: u64,
}

impl Playback {
    pub fn new(info: wav::Info) -> Playback {
        Playback { info, frame: 0 }
    }

    pub fn duration_ms(&self) -> u64 {
        self.info.duration_ms()
    }

    /// The position of the next frame to read, in milliseconds.
    pub fn position_ms(&self) -> u64 {
        self.frame * 1000 / self.info.spec.rate as u64
    }

    /// What the progress bar shows: 0..=1000.
    pub fn progress(&self) -> u32 {
        let frames = self.info.frames();
        if frames == 0 { 0 } else { (self.frame * 1000 / frames) as u32 }
    }

    pub fn at_end(&self) -> bool {
        self.frame >= self.info.frames()
    }

    /// Where in the file the next read starts.
    pub fn file_offset(&self) -> u64 {
        self.info.data_offset + self.frame * self.info.spec.frame_bytes() as u64
    }

    /// How many bytes to read next when the app's buffer holds `max` bytes: whole frames, up to the end.
    pub fn next_read(&self, max: usize) -> usize {
        let frame = self.info.spec.frame_bytes() as u64;
        let left = (self.info.frames() - self.frame.min(self.info.frames())) * frame;
        (left.min(max as u64) / frame * frame) as usize
    }

    /// `bytes` bytes were read and handed to the player.
    pub fn advance(&mut self, bytes: usize) {
        self.frame = (self.frame + bytes as u64 / self.info.spec.frame_bytes() as u64).min(self.info.frames());
    }

    /// Jump to `ms` (limited to the recording). After this the app flushes the player and reads from
    /// [`Playback::file_offset`].
    pub fn seek_ms(&mut self, ms: u64) {
        self.frame = (ms.saturating_mul(self.info.spec.rate as u64) / 1000).min(self.info.frames());
    }

    /// Jump to a point of the progress bar, 0..=1000.
    pub fn seek_progress(&mut self, permille: u32) {
        self.frame = self.info.frames() * permille.min(1000) as u64 / 1000;
    }

    /// The skip buttons: [`SKIP_MS`] forward or back.
    pub fn skip(&mut self, forward: bool) {
        let now = self.position_ms();
        self.seek_ms(if forward { now + SKIP_MS } else { now.saturating_sub(SKIP_MS) });
    }

    /// The player's own count of frames heard since the last seek tells where the listener is: the position
    /// to show while playing, which is a little behind the position that is read.
    pub fn heard_ms(&self, seek_ms: u64, heard_frames: u64) -> u64 {
        (seek_ms + heard_frames * 1000 / self.info.spec.rate as u64).min(self.duration_ms())
    }
}

/// A length for people: "0:07", "12:34", "1:02:03".
pub fn format_time(ms: u64) -> String {
    let s = ms / 1000;
    if s >= 3600 {
        format!("{}:{:02}:{:02}", s / 3600, s % 3600 / 60, s % 60)
    } else {
        format!("{}:{:02}", s / 60, s % 60)
    }
}

#[cfg(test)]
mod tests {
    use super::*;
    use alloc::vec;

    fn dt(year: u32, month: u32, day: u32, hour: u32, minute: u32) -> DateTime {
        DateTime { year, month, day, hour, minute }
    }

    #[test]
    fn dates_from_the_clock() {
        assert_eq!(DateTime::from_unix(0, 0), dt(1970, 1, 1, 0, 0));
        assert_eq!(DateTime::from_unix(1_798_103_100, 0), dt(2026, 12, 24, 9, 5));
        assert_eq!(DateTime::from_unix(1_798_103_100, 7 * 60), dt(2026, 12, 24, 16, 5)); // UTC+7
        assert_eq!(DateTime::from_unix(1_798_103_100, -10 * 60), dt(2026, 12, 23, 23, 5)); // the day before
        assert_eq!(DateTime::from_unix(951_782_400, 0), dt(2000, 2, 29, 0, 0)); // a leap day
        assert_eq!(DateTime::from_unix(951_868_799, 0), dt(2000, 2, 29, 23, 59));
        assert_eq!(DateTime::from_unix(951_868_800, 0), dt(2000, 3, 1, 0, 0));
        assert_eq!(DateTime::from_unix(1_709_164_800, 0), dt(2024, 2, 29, 0, 0));
        assert_eq!(DateTime::from_unix(1_767_225_599, 0), dt(2025, 12, 31, 23, 59));
        assert_eq!(DateTime::from_unix(1_767_225_600, 0), dt(2026, 1, 1, 0, 0));
        assert_eq!(DateTime::from_unix(0, -60), dt(1969, 12, 31, 23, 0)); // before 1970 does not wrap
        assert_eq!(DateTime::from_unix(u32::MAX, 14 * 60), dt(2106, 2, 7, 20, 28));
    }

    #[test]
    fn names() {
        let at = dt(2026, 12, 24, 16, 5);
        assert_eq!(new_name(at, |_| false), "Recording 2026-12-24 16.05.wav");
        assert_eq!(new_name(dt(2027, 1, 2, 3, 4), |_| false), "Recording 2027-01-02 03.04.wav");
        // a second and a third recording in the same minute
        assert_eq!(new_name(at, |n| n == "Recording 2026-12-24 16.05.wav"), "Recording 2026-12-24 16.05 (2).wav");
        let taken = ["Recording 2026-12-24 16.05.wav", "Recording 2026-12-24 16.05 (2).wav"];
        assert_eq!(new_name(at, |n| taken.contains(&n)), "Recording 2026-12-24 16.05 (3).wav");

        assert_eq!(DateTime::from_name("Recording 2026-12-24 16.05"), Some(at));
        assert_eq!(DateTime::from_name("Recording 2026-12-24 16.05 (2)"), Some(at));
        for bad in ["Interview", "Recording", "Recording 2026-12-24", "Recording 2026-13-24 16.05", "Recording 2026-12-00 16.05",
                    "Recording 2026-12-24 24.05", "Recording 2026-12-24 16.60", "Recording 2026/12/24 16.05",
                    "Recording 2026-12-24 16:05", "recording 2026-12-24 16.05", "Recording 20x6-12-24 16.05", ""] {
            assert_eq!(DateTime::from_name(bad), None, "{}", bad);
        }
    }

    fn wav_file(ms: u32) -> Vec<u8> {
        let bytes = ms * 96; // mono 48 kHz: 96 bytes per millisecond
        let mut f = wav::header(wav::Spec::RECORDING, bytes).to_vec();
        f.resize(44 + bytes as usize, 0);
        f
    }

    #[test]
    fn the_list() {
        let (a, b, c, d) = (wav_file(1500), wav_file(61_000), wav_file(10), wav_file(2000));
        let cut = &d[..44 + 96_000]; // a recording that lost its end: half of what the header says
        let found = [
            Found { file: "Recording 2026-12-23 09.00.wav", head: &a[..44], size: a.len() as u64 },
            Found { file: "notes.txt", head: b"hello", size: 5 },
            Found { file: "Recording 2026-12-24 16.05.wav", head: &b[..44], size: b.len() as u64 },
            Found { file: "Interview.WAV", head: &c, size: c.len() as u64 },
            Found { file: "broken.wav", head: b"RIFFxxxxWAVE", size: 12 },
            Found { file: "Recording 2026-12-24 16.05 (2).wav", head: cut, size: cut.len() as u64 },
            Found { file: "Anna.wav", head: &c, size: c.len() as u64 },
            Found { file: ".wav", head: &c, size: c.len() as u64 },
        ];
        let l = list(&found);
        let titles: Vec<&str> = l.iter().map(|e| e.title.as_str()).collect();
        assert_eq!(titles, ["Recording 2026-12-24 16.05 (2)", "Recording 2026-12-24 16.05", "Recording 2026-12-23 09.00", "Anna", "Interview"]);
        assert_eq!(l.iter().map(|e| e.duration_ms).collect::<Vec<_>>(), [1000, 61_000, 1500, 10, 10]);
        assert_eq!(l[1].date, Some(dt(2026, 12, 24, 16, 5)));
        assert_eq!((l[3].date, l[4].file.as_str()), (None, "Interview.WAV"));
        assert!(list(&[]).is_empty());
    }

    #[test]
    fn rename_and_delete_rules() {
        let none = |_: &str| false;
        let cur = "Recording 2026-12-24 16.05.wav";
        assert_eq!(rename_to("Lecture 3", cur, none), Ok("Lecture 3.wav".into()));
        assert_eq!(rename_to("  Lecture 3  ", cur, none), Ok("Lecture 3.wav".into()));
        assert_eq!(rename_to("Lecture 3.wav", cur, none), Ok("Lecture 3.wav".into())); // not ".wav.wav"
        assert_eq!(rename_to("Lecture 3 .WAV", cur, none), Ok("Lecture 3.wav".into()));
        assert_eq!(rename_to("Bài giảng số 3", cur, none), Ok("Bài giảng số 3.wav".into())); // any language (test data)
        assert_eq!(rename_to("v1.2 final", cur, none), Ok("v1.2 final.wav".into()));
        assert_eq!(rename_to("", cur, none), Err(NameError::Empty));
        assert_eq!(rename_to("   ", cur, none), Err(NameError::Empty));
        assert_eq!(rename_to(".wav", cur, none), Err(NameError::BadCharacter));
        assert_eq!(rename_to("a/b", cur, none), Err(NameError::BadCharacter));
        assert_eq!(rename_to("..\\x", cur, none), Err(NameError::BadCharacter));
        assert_eq!(rename_to("../../etc/passwd", cur, none), Err(NameError::BadCharacter));
        assert_eq!(rename_to(".hidden", cur, none), Err(NameError::BadCharacter));
        assert_eq!(rename_to("a\nb", cur, none), Err(NameError::BadCharacter));
        assert_eq!(rename_to(&"x".repeat(NAME_MAX), cur, none).map(|n| n.len()), Ok(NAME_MAX + 4));
        assert_eq!(rename_to(&"x".repeat(NAME_MAX + 1), cur, none), Err(NameError::TooLong));
        let taken = |n: &str| n == "Anna.wav" || n == cur;
        assert_eq!(rename_to("Anna", cur, taken), Err(NameError::Exists));
        assert_eq!(rename_to("Recording 2026-12-24 16.05", cur, taken), Ok(cur.into())); // its own name: no change

        assert!(is_recording_file("Anna.wav") && is_recording_file("Recording 2026-12-24 16.05 (2).wav") && is_recording_file("x.WAV"));
        for bad in ["notes.txt", "Anna", ".wav", ".hidden.wav", "../Anna.wav", "a/b.wav", "a\\b.wav", "", "wav"] {
            assert!(!is_recording_file(bad), "{}", bad);
        }
    }

    #[test]
    fn a_recording_session() {
        const FREE: u64 = 500 * 1024 * 1024;
        let mut s = Session::new(wav::Spec::RECORDING, 0);
        let mut file = s.header().to_vec();
        let block = vec![0u8; 960]; // 10 ms
        let (mut headers, mut now) = (0, 0u64);
        for i in 0..1500 {
            // 15 s, with a pause from 6 s to 8 s
            if i == 600 { s.set_paused(true); }
            if i == 800 { s.set_paused(false); }
            now += 10;
            let st = s.step(block.len(), now, FREE);
            assert_eq!(st.stop, None);
            assert_eq!(st.append, if (600..800).contains(&i) { 0 } else { 960 });
            file.extend(&block[..st.append]);
            if st.write_header {
                file[..44].copy_from_slice(&s.header());
                headers += 1;
                // what is on the disk now plays up to this moment
                assert_eq!(wav::parse(&file, file.len() as u64).unwrap().duration_ms(), s.duration_ms());
            }
        }
        assert_eq!(s.duration_ms(), 13_000); // the pause is not in the file
        assert_eq!(headers, 3); // 5, 10 and 15 s after the start (the clock, not the length: the pause counts)
        assert!(!s.paused());

        // the disk fills up: stop before appending, also while paused
        let st = s.step(960, now + 10, MIN_FREE_BYTES - 1);
        assert_eq!(st, Step { append: 0, write_header: false, stop: Some(Stop::DiskFull) });
        s.set_paused(true);
        assert_eq!(s.step(960, now + 20, 0).stop, Some(Stop::DiskFull));
        s.set_paused(false);
        assert_eq!(s.step(960, now + 30, MIN_FREE_BYTES).stop, None); // exactly the limit is still fine

        // the WAV size limit: the last whole frames are taken, then it stops
        let mut big = Session::new(wav::Spec::RECORDING, 0);
        let near = wav::MAX_DATA as usize - 500;
        assert_eq!(big.step(near, 1, FREE).append, near / 2 * 2);
        let st = big.step(960, 2, FREE);
        assert_eq!((st.append, st.stop), (500 + near % 2 - (500 + near % 2) % 2, Some(Stop::FileFull)));
        assert_eq!(big.step(960, 3, FREE), Step { append: 0, write_header: false, stop: Some(Stop::FileFull) });
    }

    #[test]
    fn playing_and_seeking() {
        let f = wav_file(20_000); // 20 s, mono 48 kHz
        let info = wav::parse(&f[..44], f.len() as u64).unwrap();
        let mut p = Playback::new(info);
        assert_eq!((p.duration_ms(), p.position_ms(), p.progress(), p.at_end(), p.file_offset()), (20_000, 0, 0, false, 44));
        assert_eq!(p.next_read(4096), 4096);
        assert_eq!(p.next_read(4097), 4096); // whole frames
        p.advance(4096);
        assert_eq!((p.position_ms(), p.file_offset()), (42, 44 + 4096));

        p.seek_ms(10_000);
        assert_eq!((p.position_ms(), p.progress(), p.file_offset()), (10_000, 500, 44 + 960_000));
        p.skip(true);
        assert_eq!(p.position_ms(), 15_000);
        p.skip(true);
        assert_eq!((p.position_ms(), p.at_end(), p.next_read(4096)), (20_000, true, 0)); // not past the end
        p.skip(false);
        assert_eq!(p.position_ms(), 15_000);
        p.seek_ms(2_000);
        p.skip(false);
        assert_eq!(p.position_ms(), 0); // not before the start
        p.seek_ms(u64::MAX);
        assert!(p.at_end());
        p.seek_progress(250);
        assert_eq!(p.position_ms(), 5_000);
        p.seek_progress(5_000);
        assert_eq!(p.progress(), 1000);

        // the end: the last read is short, and reading past it gives nothing
        p.seek_ms(19_990);
        assert_eq!(p.next_read(4096), 960);
        p.advance(960);
        assert_eq!((p.at_end(), p.next_read(4096), p.progress()), (true, 0, 1000));
        p.advance(4096);
        assert_eq!(p.position_ms(), 20_000);

        // what the listener hears: the seek point plus what the player reports as heard
        assert_eq!(p.heard_ms(5_000, 48_000), 6_000);
        assert_eq!(p.heard_ms(19_500, 96_000), 20_000);

        // stereo 44.1 kHz and an empty file
        let st = wav::Spec { rate: 44100, channels: 2 };
        let mut g = wav::header(st, 4 * 44100).to_vec();
        g.resize(44 + 4 * 44100, 0);
        let mut q = Playback::new(wav::parse(&g[..44], g.len() as u64).unwrap());
        q.seek_ms(500);
        assert_eq!((q.file_offset(), q.next_read(10)), (44 + 22050 * 4, 8));
        let e = wav::header(wav::Spec::RECORDING, 0);
        let mut z = Playback::new(wav::parse(&e, 44).unwrap());
        z.seek_progress(500);
        z.skip(true);
        assert_eq!((z.progress(), z.at_end(), z.next_read(100), z.position_ms()), (0, true, 0, 0));

        assert_eq!((format_time(0), format_time(7_900), format_time(754_000), format_time(3_723_000)),
                   ("0:00".into(), "0:07".into(), "12:34".into(), "1:02:03".into()));
    }
}
