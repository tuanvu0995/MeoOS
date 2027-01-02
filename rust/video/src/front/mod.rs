//! The front part: the process that was started. It opens files and parses none of them: what is in a film or a
//! subtitle file is read by the player process alone, and even the size of a film comes from a helper without rights
//! (docs/apps/video.md, "Reading strangers' files"). It has a window only when there is no film to show: at the start
//! without a file, under the Open window, and to say why a file cannot be played.

mod addon;
mod child;
mod files;
mod probe;
mod window;

use crate::player::CHECK;
use crate::refusal::{self, Refused};
use alloc::format;
use alloc::string::String;
use alloc::vec::Vec;
use child::Child;
use meokit::{fs, sys};
use video_core::codec::CodecId;
use video_core::wire::{Failure, FromFront, FromPlayer, Pacing};
use video_core::Volume;

struct Front {
    /// The player of the film that is shown.
    player: Option<Child>,
    /// The folder of that film, where the Open window starts; "" before there is one.
    folder: String,
    /// The name of the subtitle file that the user chose and the player has not answered for.
    subtitles: Option<String>,
    volume: Volume,
    stats: bool,
    /// `--bench`: films start at their beginning, are drawn this way and leave no position behind.
    bench: Option<Pacing>,
}

pub fn run(args: &[String]) {
    let mut args: Vec<&str> = args.iter().map(String::as_str).filter(|a| !a.is_empty()).collect();
    let mut bench = None;
    if take_flag(&mut args, "--bench") {
        let Some(pacing) = args.first().and_then(|a| Pacing::parse(a)) else {
            return meokit::println!("usage: video --bench frames|clock|shown PATH");
        };
        args.remove(0);
        bench = Some(pacing);
    }
    let stats = take_flag(&mut args, "--stats") || bench.is_some();
    let check = take_flag(&mut args, CHECK);
    let stored = files::load_volume();
    let mut front = Front { player: None, folder: String::new(), subtitles: None, volume: stored, stats, bench };
    match args.first() {
        Some(path) if check => return child::check(&files::absolute(path, "/"), stored),
        Some(path) => {
            if let Err(refused) = front.play(&files::absolute(path, "/")) {
                return refusal::show(&refused);
            }
        }
        None => front.start_empty(),
    }
    front.serve();
    if front.volume != stored {
        files::save_volume(front.volume);
    }
}

fn codec_name(codec: CodecId) -> &'static str {
    match codec {
        CodecId::H264 => "H.264",
        CodecId::H265 => "H.265",
        CodecId::Aac => "AAC",
    }
}

/// Whether the next argument is `flag`; it is taken off then.
fn take_flag(args: &mut Vec<&str>, flag: &str) -> bool {
    let there = args.first() == Some(&flag);
    if there {
        args.remove(0);
    }
    there
}

impl Front {
    /// Show the film at `path`, in place of the one that is shown. When it cannot be played that one stays.
    fn play(&mut self, path: &str) -> Result<(), Refused> {
        match self.try_play(path) {
            Err((refused, Some(_))) if addon::AVAILABLE && !addon::installed() => {
                // the pictures need the add-on: ask for it, and begin again with a new player
                let name = String::from(fs::file_name(path));
                if addon::install(&name) {
                    self.try_play(path).map_err(|(refused, _)| refused)
                } else {
                    Err(refused)
                }
            }
            other => other.map_err(|(refused, _)| refused),
        }
    }

    /// One player for the film. With a refusal, the codec of its pictures that the add-on would be needed for.
    fn try_play(&mut self, path: &str) -> Result<(), (Refused, Option<CodecId>)> {
        let name = String::from(fs::file_name(path));
        let refused = |codec| Refused::Film { name: name.clone(), codec };
        let film = files::open(path).ok_or_else(|| (refused(None), None))?;
        let source = files::Source::of(path, &film);
        // the player cannot change the size of its window, so it has to be known before it starts
        let size = probe::size(path).ok_or_else(|| (refused(None), None))?;
        let start = if self.bench.is_some() { 0 } else { source.position() };
        let mut player = Child::spawn(&film, files::window_size(size), self.volume, start, source, self.bench)
            .ok_or_else(|| (refused(None), None))?;
        let mut asked = None;
        loop {
            match player.receive() {
                Some(FromPlayer::Ready) => break,
                Some(FromPlayer::Needs { picture, sound }) => {
                    let installed = addon::installed();
                    if let Some(codec) = picture {
                        asked = Some(codec);
                        if !installed || !player.decoders.start_picture(codec) {
                            return Err((refused(Some(codec_name(codec))), Some(codec)));
                        }
                    }
                    if sound {
                        player.decoders.start_sound(installed);
                    }
                }
                Some(FromPlayer::Failed(failure)) => {
                    let missing = match failure {
                        Failure::NoH264 => Some(CodecId::H264),
                        Failure::NoH265 => Some(CodecId::H265),
                        Failure::Unsupported | Failure::NotRestricted => None,
                    };
                    // a decoder that cannot be loaded: name the codec, and offer no installation again
                    let unusable = asked.filter(|_| player.decoders.picture_not_loaded());
                    return Err((refused(missing.or(unusable).map(codec_name)), missing));
                }
                Some(_) => {}
                None => return Err((refused(None), None)),
            }
        }
        player.decoders.close();
        // only now: a large file would fill the pipe while the player still waits for its decoders
        if let Some((name, content)) = files::subtitles_beside(path) {
            player.send(&FromFront::Subtitles { name, content });
        }
        if let Some(mut old) = self.player.replace(player) {
            old.send(&FromFront::Quit);
            while let Some(message) = old.receive() {
                self.note(message, &old.source);
            }
        }
        self.folder = fs::parent(path);
        Ok(())
    }

    /// The window without a film, until a film plays or the window is closed.
    fn start_empty(&mut self) {
        while self.player.is_none() {
            let Some(path) = window::ask(&self.folder, window::FILMS, true) else { return };
            if let Err(refused) = self.play(&path) {
                refusal::show(&refused);
            }
        }
    }

    /// Listen to the player until it ends.
    fn serve(&mut self) {
        while let Some(message) = self.player.as_mut().and_then(Child::receive) {
            match message {
                FromPlayer::OpenFilm => self.open_another(),
                FromPlayer::OpenSubtitles => self.add_subtitles(),
                FromPlayer::Subtitles(taken) => self.subtitles_answered(taken),
                other => {
                    if let Some(player) = self.player.take() {
                        self.note(other, &player.source);
                        self.player = Some(player);
                    }
                }
            }
        }
    }

    /// What needs no answer.
    fn note(&mut self, message: FromPlayer, source: &files::Source) {
        match message {
            // the numbers are the player's: at worst the film starts at a wrong place
            FromPlayer::Position { at_ms, total_ms } if self.bench.is_none() => source.remember(at_ms, total_ms),
            FromPlayer::Volume { level, muted } => self.volume = Volume::from_parts(level, muted),
            // The number is not trusted and need not be: the kernel takes only a window of this process or of its
            // child, on screen. A refusal is left alone, and the screen then simply locks.
            FromPlayer::Playing { window, on } => {
                sys::idle_inhibit(window, on);
            }
            FromPlayer::Stats { shown, dropped, sound, underruns, full } if self.stats => {
                let sound = if sound { "with" } else { "without" };
                let place = match self.bench {
                    Some(_) if full => ", full screen",
                    Some(_) => ", window",
                    None => "",
                };
                meokit::println!(
                    "video: {shown} pictures shown, {dropped} dropped, {sound} sound, {underruns} underruns{place}"
                );
            }
            _ => {}
        }
    }

    fn open_another(&mut self) {
        let chosen = window::ask(&self.folder, window::FILMS, false);
        let failed = chosen.as_ref().and_then(|path| self.play(path).err());
        if chosen.is_none() || failed.is_some() {
            self.answer(&FromFront::Cancel);
        }
        if let Some(refused) = failed {
            refusal::show(&refused);
        }
    }

    fn add_subtitles(&mut self) {
        let Some(path) = window::ask(&self.folder, window::SUBTITLES, false) else {
            return self.answer(&FromFront::Cancel);
        };
        match files::subtitles(&path) {
            Ok((name, content)) => {
                self.subtitles = Some(name.clone());
                self.answer(&FromFront::Subtitles { name, content });
            }
            Err(e) => {
                let name = String::from(fs::file_name(&path));
                self.answer(&FromFront::Cancel);
                refusal::show(&Refused::Subtitles { name, reason: format!("{}.", e.message()) });
            }
        }
    }

    /// The player has read a subtitle file. Only for one that the user chose is a failure said: a file beside the
    /// film with nothing in it is left out without a word.
    fn subtitles_answered(&mut self, taken: bool) {
        let Some(name) = self.subtitles.take().filter(|_| !taken) else { return };
        self.answer(&FromFront::Cancel);
        refusal::show(&Refused::Subtitles { name, reason: String::from("It has no subtitles.") });
    }

    fn answer(&mut self, message: &FromFront) {
        if let Some(player) = &mut self.player {
            player.send(message);
        }
    }
}
