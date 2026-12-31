//! Texts of the control bar and the subtitles menu.

use alloc::format;
use alloc::string::String;

/// A time as HH:MM:SS, rounded down.
pub fn clock(micros: i64) -> String {
    let s = micros.max(0) / 1_000_000;
    format!("{:02}:{:02}:{:02}", s / 3600, s / 60 % 60, s % 60)
}

/// The languages that files name most often: the two codes of ISO 639-2 (they differ for some), the one of 639-1.
const LANGUAGES: [(&str, &str, &str, &str); 30] = [
    ("ara", "ara", "ar", "Arabic"),
    ("bul", "bul", "bg", "Bulgarian"),
    ("ces", "cze", "cs", "Czech"),
    ("dan", "dan", "da", "Danish"),
    ("deu", "ger", "de", "German"),
    ("ell", "gre", "el", "Greek"),
    ("eng", "eng", "en", "English"),
    ("fas", "per", "fa", "Persian"),
    ("fin", "fin", "fi", "Finnish"),
    ("fra", "fre", "fr", "French"),
    ("heb", "heb", "he", "Hebrew"),
    ("hin", "hin", "hi", "Hindi"),
    ("hun", "hun", "hu", "Hungarian"),
    ("ind", "ind", "id", "Indonesian"),
    ("ita", "ita", "it", "Italian"),
    ("jpn", "jpn", "ja", "Japanese"),
    ("kor", "kor", "ko", "Korean"),
    ("msa", "may", "ms", "Malay"),
    ("nld", "dut", "nl", "Dutch"),
    ("nor", "nob", "no", "Norwegian"),
    ("pol", "pol", "pl", "Polish"),
    ("por", "por", "pt", "Portuguese"),
    ("ron", "rum", "ro", "Romanian"),
    ("rus", "rus", "ru", "Russian"),
    ("spa", "spa", "es", "Spanish"),
    ("swe", "swe", "sv", "Swedish"),
    ("tha", "tha", "th", "Thai"),
    ("tur", "tur", "tr", "Turkish"),
    ("vie", "vie", "vi", "Vietnamese"),
    ("zho", "chi", "zh", "Chinese"),
];

/// The English name of a language code such as "vie" or "pt-BR"; `None` for one that is not in the table.
pub fn language(code: &str) -> Option<&'static str> {
    let main = code.split(['-', '_']).next().unwrap_or_default();
    let is = |c: &str| c.eq_ignore_ascii_case(main);
    LANGUAGES.iter().find(|l| is(l.0) || is(l.1) || is(l.2)).map(|l| l.3)
}
