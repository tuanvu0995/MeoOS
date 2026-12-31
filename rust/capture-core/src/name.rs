//! Where a screenshot goes: `<home>/Pictures/Screenshots/Screenshot_YYYY-MM-DD_HH-MM-SS.png` (or the
//! Desktop folder), with the folders created when missing and a number added when the name is taken.
//! File access goes through the `Files` trait, so nothing here touches a disk.

use alloc::format;
use alloc::string::String;

/// A calendar date and time of day, already in the time zone the user sees.
#[derive(Clone, Copy, Debug, PartialEq, Eq)]
pub struct DateTime {
    pub year: i32,
    pub month: u8,
    pub day: u8,
    pub hour: u8,
    pub minute: u8,
    pub second: u8,
}

impl DateTime {
    /// From the system's local time text ("Fri Dec 18 10:53:02 +07 2026"). None for any other form.
    pub fn from_text(text: &str) -> Option<DateTime> {
        const MONTHS: [&str; 12] = ["Jan", "Feb", "Mar", "Apr", "May", "Jun", "Jul", "Aug", "Sep", "Oct", "Nov", "Dec"];
        let mut it = text.split_whitespace().skip(1);
        let month = it.next()?;
        let month = MONTHS.iter().position(|m| *m == month)? as u8 + 1;
        let day = it.next()?.parse().ok()?;
        let mut time = it.next()?.split(':').map(|p| p.parse::<u8>().ok());
        let (hour, minute, second) = (time.next()??, time.next()??, time.next()??);
        let year = it.last()?.parse().ok()?;
        Some(DateTime { year, month, day, hour, minute, second })
    }

    /// From seconds since 1970-01-01 00:00:00 UTC plus the zone's offset from UTC in seconds.
    pub fn from_unix(seconds: i64, utc_offset: i32) -> DateTime {
        let t = seconds + i64::from(utc_offset);
        let (days, rest) = (t.div_euclid(86400), t.rem_euclid(86400));
        // Days to a civil date in the Gregorian calendar, with years starting on 1 March (era = 400 years).
        let z = days + 719_468;
        let era = z.div_euclid(146_097);
        let doe = z.rem_euclid(146_097);
        let yoe = (doe - doe / 1460 + doe / 36_524 - doe / 146_096) / 365;
        let doy = doe - (365 * yoe + yoe / 4 - yoe / 100);
        let mp = (5 * doy + 2) / 153;
        let day = (doy - (153 * mp + 2) / 5 + 1) as u8;
        let month = (if mp < 10 { mp + 3 } else { mp - 9 }) as u8;
        let year = (yoe + era * 400 + i64::from(month <= 2)) as i32;
        DateTime { year, month, day, hour: (rest / 3600) as u8, minute: (rest % 3600 / 60) as u8, second: (rest % 60) as u8 }
    }
}

/// The folders a screenshot file can be saved to. (The clipboard is a third destination; it has no file.)
#[derive(Clone, Copy, Debug, PartialEq, Eq)]
pub enum SaveTo {
    Screenshots,
    Desktop,
}

/// Names tried for one second before giving up: the plain name, then `_2` to `_99`.
pub const MAX_SAME_SECOND: u32 = 99;

/// The file name for a capture taken at `t`. `n` is 1 for the first file of that second; later ones get
/// `_2`, `_3` and so on before the extension.
pub fn file_name(t: &DateTime, n: u32) -> String {
    let stamp =
        format!("Screenshot_{:04}-{:02}-{:02}_{:02}-{:02}-{:02}", t.year, t.month, t.day, t.hour, t.minute, t.second);
    if n <= 1 {
        format!("{stamp}.png")
    } else {
        format!("{stamp}_{n}.png")
    }
}

fn join(dir: &str, name: &str) -> String {
    format!("{}/{}", dir.trim_end_matches('/'), name)
}

/// The folder for `dest` under the user's home folder, and how many of its last components this app may
/// create (the home folder itself is never created).
fn folder(home: &str, dest: SaveTo) -> (String, &'static [&'static str]) {
    match dest {
        SaveTo::Screenshots => (join(home, "Pictures/Screenshots"), &["Pictures", "Screenshots"]),
        SaveTo::Desktop => (join(home, "Desktop"), &["Desktop"]),
    }
}

/// The path for a screen recording that starts at `t`: `<home>/Videos/Recordings/Recording_....webm`, or the
/// Desktop folder, with the same rules as `prepare` follows for a screenshot.
pub fn prepare_recording(files: &mut impl Files, home: &str, dest: SaveTo, t: &DateTime) -> Result<String, Error> {
    let (dir, parts): (String, &[&str]) = match dest {
        SaveTo::Screenshots => (join(home, "Videos/Recordings"), &["Videos", "Recordings"]),
        SaveTo::Desktop => (join(home, "Desktop"), &["Desktop"]),
    };
    let stamp =
        format!("Recording_{:04}-{:02}-{:02}_{:02}-{:02}-{:02}", t.year, t.month, t.day, t.hour, t.minute, t.second);
    let name = |n| if n <= 1 { format!("{stamp}.webm") } else { format!("{stamp}_{n}.webm") };
    let mut path = String::from(home.trim_end_matches('/'));
    for part in parts {
        path = join(&path, part);
        if !files.exists(&path) && !files.create_dir(&path) {
            return Err(Error::NoFolder);
        }
    }
    (1..=MAX_SAME_SECOND).map(|n| join(&dir, &name(n))).find(|p| !files.exists(p)).ok_or(Error::NoFreeName)
}

/// The file system as this module needs it. The app implements it over `fs`; tests use a list in memory.
pub trait Files {
    /// Is there a file or folder at `path`?
    fn exists(&self, path: &str) -> bool;
    /// Create one folder whose parent exists. False when it could not be created.
    fn create_dir(&mut self, path: &str) -> bool;
}

/// Why no path could be chosen.
#[derive(Clone, Copy, Debug, PartialEq, Eq)]
pub enum Error {
    /// The destination folder is missing and could not be created (no home folder, read-only disk, no permission).
    NoFolder,
    /// Every name for this second is taken (`MAX_SAME_SECOND`).
    NoFreeName,
}

/// Make sure the destination folder exists and return the full path of a file name that is free.
/// The file is not created here: the caller writes it next, and nothing else in the session saves
/// screenshots, so the name stays free in between.
pub fn prepare(files: &mut impl Files, home: &str, dest: SaveTo, t: &DateTime) -> Result<String, Error> {
    let (dir, parts) = folder(home, dest);
    let mut path = String::from(home.trim_end_matches('/'));
    for part in parts {
        path = join(&path, part);
        if !files.exists(&path) && !files.create_dir(&path) {
            return Err(Error::NoFolder);
        }
    }
    (1..=MAX_SAME_SECOND).map(|n| join(&dir, &file_name(t, n))).find(|p| !files.exists(p)).ok_or(Error::NoFreeName)
}

/// Photos numbered or named for one second before giving up.
pub const MAX_PHOTOS: u32 = 9999;

/// The name of a photo: `IMG_YYYYMMDD_HHMMSS.jpg` for its `n`-th photo of that second (`_2`, `_3`, ... from
/// the second one on), or `IMG_<n>.jpg` while the clock is not set (`t` is `None`).
pub fn photo_name(t: Option<&DateTime>, n: u32) -> String {
    match t {
        None => format!("IMG_{n}.jpg"),
        Some(t) => {
            let stamp = format!("IMG_{:04}{:02}{:02}_{:02}{:02}{:02}", t.year, t.month, t.day, t.hour, t.minute, t.second);
            if n <= 1 {
                format!("{stamp}.jpg")
            } else {
                format!("{stamp}_{n}.jpg")
            }
        }
    }
}

/// As `prepare`, for a photo: the path of a free name in `<home>/Pictures/Camera`.
pub fn prepare_photo(files: &mut impl Files, home: &str, t: Option<&DateTime>) -> Result<String, Error> {
    let mut dir = String::from(home.trim_end_matches('/'));
    for part in ["Pictures", "Camera"] {
        dir = join(&dir, part);
        if !files.exists(&dir) && !files.create_dir(&dir) {
            return Err(Error::NoFolder);
        }
    }
    let last = if t.is_some() { MAX_SAME_SECOND } else { MAX_PHOTOS };
    (1..=last).map(|n| join(&dir, &photo_name(t, n))).find(|p| !files.exists(p)).ok_or(Error::NoFreeName)
}

#[cfg(test)]
mod tests {
    use super::*;
    use std::collections::BTreeSet;

    const T: DateTime = DateTime { year: 2026, month: 12, day: 24, hour: 14, minute: 5, second: 9 };

    /// Paths that exist; `read_only` refuses every create_dir.
    #[derive(Default)]
    struct Fake {
        paths: BTreeSet<String>,
        read_only: bool,
        created: Vec<String>,
    }

    impl Fake {
        fn with(paths: &[&str]) -> Fake {
            Fake { paths: paths.iter().map(|p| p.to_string()).collect(), ..Fake::default() }
        }
    }

    impl Files for Fake {
        fn exists(&self, path: &str) -> bool {
            self.paths.contains(path)
        }
        fn create_dir(&mut self, path: &str) -> bool {
            let parent = &path[..path.rfind('/').unwrap()];
            if self.read_only || !self.paths.contains(parent) {
                return false;
            }
            self.paths.insert(path.to_string());
            self.created.push(path.to_string());
            true
        }
    }

    #[test]
    fn names() {
        assert_eq!(file_name(&T, 1), "Screenshot_2026-12-24_14-05-09.png");
        assert_eq!(file_name(&T, 0), "Screenshot_2026-12-24_14-05-09.png");
        assert_eq!(file_name(&T, 2), "Screenshot_2026-12-24_14-05-09_2.png");
        let early = DateTime { year: 987, month: 1, day: 2, hour: 0, minute: 0, second: 0 };
        assert_eq!(file_name(&early, 1), "Screenshot_0987-01-02_00-00-00.png");
    }

    #[test]
    fn photo_names() {
        assert_eq!(photo_name(Some(&T), 1), "IMG_20261224_140509.jpg");
        assert_eq!(photo_name(Some(&T), 2), "IMG_20261224_140509_2.jpg");
        assert_eq!(photo_name(None, 3), "IMG_3.jpg");
        let mut fs = Fake::with(&["/root"]);
        let first = prepare_photo(&mut fs, "/root", None).unwrap();
        assert_eq!(first, "/root/Pictures/Camera/IMG_1.jpg");
        fs.paths.insert(first);
        assert_eq!(prepare_photo(&mut fs, "/root", None).unwrap(), "/root/Pictures/Camera/IMG_2.jpg");
        assert_eq!(fs.created, ["/root/Pictures", "/root/Pictures/Camera"]);
    }

    #[test]
    fn names_sort_by_time() {
        let later = DateTime { second: 10, ..T };
        assert!(file_name(&T, 1) < file_name(&later, 1));
        let next_year = DateTime { year: 2027, month: 1, day: 1, hour: 0, minute: 0, second: 0 };
        assert!(file_name(&later, 1) < file_name(&next_year, 1));
    }

    #[test]
    fn dates_from_unix_time() {
        let d = |s, off| DateTime::from_unix(s, off);
        assert_eq!(d(0, 0), DateTime { year: 1970, month: 1, day: 1, hour: 0, minute: 0, second: 0 });
        assert_eq!(d(951_782_400, 0), DateTime { year: 2000, month: 2, day: 29, hour: 0, minute: 0, second: 0 });
        assert_eq!(d(951_868_799, 0), DateTime { year: 2000, month: 2, day: 29, hour: 23, minute: 59, second: 59 });
        assert_eq!(d(951_868_800, 0), DateTime { year: 2000, month: 3, day: 1, hour: 0, minute: 0, second: 0 });
        // 2026-12-24 07:05:09 UTC is 14:05:09 at UTC+7.
        assert_eq!(d(1_798_095_909, 7 * 3600), T);
        // The offset can move the date: 23:30 UTC on 31 December is next year at UTC+7, and still 1969 west of UTC.
        assert_eq!(d(1_798_759_800, 7 * 3600).year, 2027);
        assert_eq!(d(0, -3600), DateTime { year: 1969, month: 12, day: 31, hour: 23, minute: 0, second: 0 });
        assert_eq!(d(4_107_542_400, 0), DateTime { year: 2100, month: 3, day: 1, hour: 0, minute: 0, second: 0 });
    }

    #[test]
    fn dates_from_the_system_text() {
        assert_eq!(DateTime::from_text("Thu Dec 24 14:05:09 +07 2026"), Some(T));
        assert_eq!(DateTime::from_text("Sat Jan  2 00:00:00 UTC 2027").map(|t| (t.year, t.month, t.day)), Some((2027, 1, 2)));
        for bad in ["", "Thu", "Thu Foo 24 14:05:09 +07 2026", "Thu Dec 24 14:05 +07 2026", "Thu Dec 24 14:05:09"] {
            assert_eq!(DateTime::from_text(bad), None, "{bad:?}");
        }
    }

    #[test]
    fn folders_are_created_in_order() {
        let mut fs = Fake::with(&["/home/ann"]);
        let p = prepare(&mut fs, "/home/ann", SaveTo::Screenshots, &T).unwrap();
        assert_eq!(p, "/home/ann/Pictures/Screenshots/Screenshot_2026-12-24_14-05-09.png");
        assert_eq!(fs.created, ["/home/ann/Pictures", "/home/ann/Pictures/Screenshots"]);
        assert!(!fs.exists(&p), "the file itself is left to the caller");
    }

    #[test]
    fn existing_folders_are_left_alone() {
        let mut fs = Fake::with(&["/home/ann", "/home/ann/Pictures", "/home/ann/Desktop"]);
        prepare(&mut fs, "/home/ann/", SaveTo::Screenshots, &T).unwrap();
        assert_eq!(fs.created, ["/home/ann/Pictures/Screenshots"]);
        let p = prepare(&mut fs, "/home/ann/", SaveTo::Desktop, &T).unwrap();
        assert_eq!(p, "/home/ann/Desktop/Screenshot_2026-12-24_14-05-09.png");
        assert_eq!(fs.created.len(), 1);
    }

    #[test]
    fn a_taken_name_gets_a_number() {
        let dir = "/home/ann/Pictures/Screenshots";
        let mut fs = Fake::with(&["/home/ann", "/home/ann/Pictures", dir]);
        for expected in ["", "_2", "_3"] {
            let p = prepare(&mut fs, "/home/ann", SaveTo::Screenshots, &T).unwrap();
            assert_eq!(p, format!("{dir}/Screenshot_2026-12-24_14-05-09{expected}.png"));
            fs.paths.insert(p);
        }
        // Another second starts again without a number.
        let p = prepare(&mut fs, "/home/ann", SaveTo::Screenshots, &DateTime { second: 10, ..T }).unwrap();
        assert!(p.ends_with("14-05-10.png"));
    }

    #[test]
    fn gives_up_after_the_last_number() {
        let dir = "/home/ann/Desktop";
        let mut fs = Fake::with(&["/home/ann", dir]);
        for n in 1..=MAX_SAME_SECOND {
            fs.paths.insert(format!("{dir}/{}", file_name(&T, n)));
        }
        assert_eq!(prepare(&mut fs, "/home/ann", SaveTo::Desktop, &T), Err(Error::NoFreeName));
    }

    #[test]
    fn a_folder_that_cannot_be_created_is_an_error() {
        let mut fs = Fake::with(&["/home/ann"]);
        fs.read_only = true;
        assert_eq!(prepare(&mut fs, "/home/ann", SaveTo::Screenshots, &T), Err(Error::NoFolder));
        let mut no_home = Fake::with(&[]);
        assert_eq!(prepare(&mut no_home, "/home/ann", SaveTo::Desktop, &T), Err(Error::NoFolder));
        assert!(no_home.created.is_empty(), "the home folder is never created");
    }

    #[test]
    fn a_home_at_the_root_works() {
        let mut fs = Fake::with(&[""]);
        let p = prepare(&mut fs, "/", SaveTo::Desktop, &T).unwrap();
        assert_eq!(p, "/Desktop/Screenshot_2026-12-24_14-05-09.png");
    }
}
