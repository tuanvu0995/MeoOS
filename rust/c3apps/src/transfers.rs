//! The pastes of a program and their window ("Copying" or "Moving", docs/ui/design-system.md): the queue of the
//! engine (copyjob.rs) on the real file system, the rows, the question about a name that is taken and the one
//! before stopping. Files uses it; a desktop can use it the same way.

use crate::drives_rules as drives;
use crate::copyjob::{Answer, Job, Queue, Status};
use crate::diskfs::RealDisk;
use alloc::format;
use alloc::string::String;
use alloc::vec::Vec;
use meokit::fs;
use meokit::size::short;
use meokit::sys;
use meokit::ui::{job_row_height, key, theme, CloseReason, Last, Ui};

const WINDOW_W: i32 = 360;
/// A paste shorter than this shows no window.
const SHOW_AFTER_MS: u32 = 1000;
/// Longest a call of `work` copies before it returns.
const SLICE_MS: u32 = 15;
/// Heights of the two questions.
// the client heights of the drawn windows (176 and 92 with the frame)
const CLASH_H: i32 = 150;
const STOP_H: i32 = 66;

/// A paste that has ended: its folder and the names it put there, to select them.
pub struct Finished {
    pub into: String,
    pub names: Vec<String>,
    pub moved: bool,
    /// (from, to) of each item of a move.
    pub pairs: Vec<(String, String)>,
    /// (from, to) of each item, moved or copied, that took a name nothing had: what undo can take back.
    pub made: Vec<(String, String)>,
    /// The job was started by [`Transfers::relocate`].
    pub relocated: bool,
}

struct About {
    /// The first item's name: what a row is called before the work starts.
    name: String,
    into: String,
    /// Every path the job reads or writes: the sources and the destination folder.
    paths: Vec<String>,
    /// How many files and folders were pasted.
    items: usize,
    /// The clipboard text of the Cut this job pastes.
    cut_text: Option<String>,
    relocated: bool,
    started: Option<u32>,
    /// The folder of a failed job has been told to the windows; the job stays listed until it is read.
    told: bool,
}

#[derive(Default)]
pub struct Transfers {
    queue: Queue,
    disk: RealDisk,
    /// Parallel to `queue.jobs`.
    about: Vec<About>,
    finished: Vec<Finished>,
    asking_stop: bool,
    apply_all: bool,
    /// The system asked to close: the window shows at once and says why it stays.
    ending: bool,
    /// The window has been drawn since then.
    held: bool,
}

fn made(job: &Job) -> Vec<(String, String)> {
    job.standing().iter().filter(|p| !job.replaced.contains(&p.1)).cloned().collect()
}

/// Leave room so that what follows ends at the bottom of the window.
fn push_down(ui: &mut Ui, above: i32) {
    let room = ui.height_available() - theme::CTRL_H - above;
    if room > 0 {
        ui.spacer(room);
    }
}

/// "1 min 40 s"
fn duration(seconds: u64) -> String {
    match (seconds / 3600, seconds / 60 % 60, seconds % 60) {
        (0, 0, s) => format!("{} s", s),
        (0, m, s) => format!("{} min {} s", m, s),
        (h, m, _) => format!("{} h {} min", h, m),
    }
}

impl Transfers {
    /// Start a copy (or with `cut` a move) of `sources` into `into`. The message says why it cannot start.
    /// The clipboard stays as it is: for a paste after Cut there is [`paste_cut`](Transfers::paste_cut).
    pub fn paste(&mut self, sources: &[String], into: &str, cut: bool) -> Result<(), String> {
        self.start(sources, into, cut, None)
    }

    /// Paste what was cut: `cut_text` is the clipboard it came from, which is emptied when the move is done.
    pub fn paste_cut(&mut self, sources: &[String], into: &str, cut_text: String) -> Result<(), String> {
        self.start(sources, into, true, Some(cut_text))
    }

    fn start(&mut self, sources: &[String], into: &str, cut: bool, cut_text: Option<String>) -> Result<(), String> {
        let job = Job::new(&mut self.disk, sources, into, cut)?;
        let name = sources.first().map(|s| String::from(fs::file_name(s))).unwrap_or_default();
        let mut paths = sources.to_vec();
        paths.push(String::from(into));
        self.add(job, About { paths, name, into: String::from(into), items: sources.len(), cut_text, relocated: false, started: None, told: false });
        Ok(())
    }

    /// Move each `from` to the path beside it ([`Job::relocate`]); all destinations are on one drive.
    pub fn relocate(&mut self, pairs: &[(String, String)]) -> Result<(), String> {
        let job = Job::relocate(&mut self.disk, pairs)?;
        let (name, into) = pairs.first().map(|p| (String::from(fs::file_name(&p.0)), fs::parent(&p.1))).unwrap_or_default();
        let paths = pairs.iter().flat_map(|p| [p.0.clone(), p.1.clone()]).collect();
        self.add(job, About { paths, name, into, items: pairs.len(), cut_text: None, relocated: true, started: None, told: false });
        Ok(())
    }

    fn add(&mut self, job: Job, about: About) {
        self.queue.add(job);
        self.about.push(about);
    }

    /// Is a job reading from or writing into the volume mounted at `root`?
    pub fn touches(&self, root: &str) -> bool {
        let jobs = self.queue.jobs.iter().zip(&self.about);
        jobs.filter(|(j, _)| !matches!(j.status(), Status::Failed(_))).any(|(_, a)| a.paths.iter().any(|p| drives::within(p, root)))
    }

    /// Is a job writing to the volume at `root`: into it, or moving out of it, which removes there?
    pub fn writes(&self, root: &str) -> bool {
        let jobs = self.queue.jobs.iter().zip(&self.about);
        jobs.filter(|(j, _)| !matches!(j.status(), Status::Failed(_)))
            .any(|(j, a)| drives::within(&a.into, root) || j.moves() && a.paths.iter().any(|p| drives::within(p, root)))
    }

    /// The drive at `root` is gone: its jobs leave the list, as what they would say has been said.
    pub fn dismiss(&mut self, root: &str) {
        for i in (0..self.queue.jobs.len()).rev() {
            if !self.about[i].paths.iter().any(|p| drives::within(p, root)) {
                continue;
            }
            if matches!(self.queue.jobs[i].status(), Status::Failed(_)) {
                // `collect` has told its folder already, or does so now
                self.collect();
                if i < self.queue.jobs.len() && matches!(self.queue.jobs[i].status(), Status::Failed(_)) {
                    self.queue.jobs.remove(i);
                    self.about.remove(i);
                }
            } else {
                // removes what is half written, also on a drive that stays
                if drives::within(&self.about[i].into, root) {
                    self.queue.jobs[i].drive_gone();
                }
                self.queue.jobs[i].cancel(&mut self.disk);
            }
        }
        self.collect();
    }

    /// Of the jobs on the volume at `root` that did not end well: (items not done, items in all, all are moves).
    pub fn lost(&self, root: &str) -> Option<(usize, usize, bool)> {
        let mut sum: Option<(usize, usize, bool)> = None;
        for (job, about) in self.queue.jobs.iter().zip(&self.about) {
            if about.paths.iter().any(|p| drives::within(p, root)) {
                let (left, all) = if drives::within(&about.into, root) { job.unstored() } else { job.left() };
                let s = sum.unwrap_or((0, 0, true));
                sum = Some((s.0 + left, s.1 + all, s.2 && job.moves()));
            }
        }
        sum
    }

    /// Is anything unfinished or still to be read by the user?
    pub fn busy(&self) -> bool {
        !self.queue.jobs.is_empty()
    }

    /// "Copying 3 items" or "Moving 1 item" while a paste is under way.
    pub fn under_way(&self) -> Option<String> {
        let going = |(j, _): &(&Job, &About)| !matches!(j.status(), Status::Failed(_));
        let mut items = 0;
        let mut moving = true;
        for (job, about) in self.queue.jobs.iter().zip(&self.about).filter(going) {
            items += about.items;
            moving &= job.moves();
        }
        let verb = if moving { "Moving" } else { "Copying" };
        (items > 0).then(|| format!("{} {} item{}", verb, items, if items == 1 { "" } else { "s" }))
    }

    /// The system is logging out or going down: tell the user what `ui`'s window waits for, and open the paste's
    /// window at once.
    pub fn hold(&mut self, ui: &mut Ui) {
        if let Some(why) = self.under_way() {
            ui.hold_close(&why);
            self.ending = true;
        }
    }

    pub fn holding(&self) -> bool {
        self.ending
    }

    /// Has the paste's window taken over holding, so that another one may close?
    pub fn handed_over(&self) -> bool {
        self.ending && self.held
    }

    /// The pastes that have ended since the last call.
    pub fn take_finished(&mut self) -> Vec<Finished> {
        core::mem::take(&mut self.finished)
    }

    /// The job that waits for an answer, if one does.
    fn asking(&self) -> Option<usize> {
        self.queue.jobs.iter().position(|j| matches!(j.status(), Status::Asking(_)))
    }

    /// Copy for a moment. True while there is more to do right now.
    pub fn work(&mut self) -> bool {
        let start = sys::now_ms();
        let mut more = false;
        loop {
            self.queue.step(&mut self.disk);
            self.collect();
            // the first job of the drive decides: one that waits for an answer stops the queue
            let working = self.queue.jobs.iter().find(|j| !matches!(j.status(), Status::Failed(_))).is_some_and(|j| *j.status() == Status::Working);
            if !working {
                break;
            }
            more = true;
            if sys::now_ms().wrapping_sub(start) >= SLICE_MS {
                break;
            }
        }
        if let (Some(i), None) = (self.queue.jobs.iter().position(|j| *j.status() == Status::Working), self.asking()) {
            self.about[i].started.get_or_insert(start);
        }
        more
    }

    /// Take the jobs that ended out of the queue.
    fn collect(&mut self) {
        let mut i = 0;
        while i < self.queue.jobs.len() {
            match self.queue.jobs[i].status() {
                Status::Done | Status::Cancelled => {
                    let job = self.queue.jobs.remove(i);
                    let about = self.about.remove(i);
                    let done = *job.status() == Status::Done;
                    // what was copied after the Cut stays
                    if done && about.cut_text.is_some_and(|t| t == sys::clipboard_get()) {
                        sys::clipboard_set("");
                    }
                    let moved = job.moves();
                    let made = made(&job);
                    let pairs = if moved { job.pairs } else { Vec::new() };
                    self.finished.push(Finished { into: about.into, names: job.placed, moved, pairs, made, relocated: about.relocated });
                }
                // part of the work may be done: what is shown of the folder is read again
                Status::Failed(_) if !self.about[i].told => {
                    self.about[i].told = true;
                    let job = &self.queue.jobs[i];
                    let pairs = if job.moves() { job.pairs.clone() } else { Vec::new() };
                    let (into, relocated) = (self.about[i].into.clone(), self.about[i].relocated);
                    self.finished.push(Finished { into, names: job.placed.clone(), moved: job.moves(), pairs, made: made(job), relocated });
                    i += 1;
                }
                _ => i += 1,
            }
        }
    }

    fn visible_rows(&self) -> i32 {
        let bar = |j: &Job| *j.status() == Status::Working && j.bytes_done > 0;
        let n = self.queue.jobs.len();
        self.queue.jobs.iter().enumerate().map(|(i, j)| job_row_height(bar(j), i == 0, i + 1 == n)).sum()
    }

    /// Is the window a question: a name that is taken, or whether to stop?
    pub fn question(&self) -> bool {
        self.asking_stop || self.asking().is_some()
    }

    /// The title and size of the window while it should be open: at once for a question or an error, after a
    /// second otherwise.
    pub fn window(&mut self) -> Option<(&'static str, i32, i32)> {
        if self.queue.jobs.is_empty() {
            self.asking_stop = false;
            self.ending = false;
            self.held = false;
            return None;
        }
        let now = sys::now_ms();
        let urgent = self.ending || self.asking().is_some() || self.queue.jobs.iter().any(|j| matches!(j.status(), Status::Failed(_)));
        let old = self.about.iter().any(|a| a.started.is_some_and(|s| now.wrapping_sub(s) >= SHOW_AFTER_MS));
        if !urgent && !old {
            return None;
        }
        // a question is Files asking; the progress rows are named by what they do
        let title = if self.question() {
            "Files"
        } else if self.queue.jobs.iter().all(|j| j.moves()) {
            "Moving"
        } else {
            "Copying"
        };
        let height = if self.asking_stop {
            STOP_H
        } else if self.asking().is_some() {
            CLASH_H
        } else {
            self.visible_rows()
        };
        Some((title, WINDOW_W, height))
    }

    fn cancel(&mut self, i: usize) {
        self.queue.jobs[i].cancel(&mut self.disk);
        if matches!(self.queue.jobs[i].status(), Status::Failed(_)) {
            self.queue.jobs.remove(i);
            self.about.remove(i);
        } else {
            self.collect();
        }
    }

    fn stop_all(&mut self) {
        while !self.queue.jobs.is_empty() {
            self.cancel(0);
        }
    }

    /// Draw the window.
    pub fn draw(&mut self, ui: &mut Ui) {
        ui.intercept_close(true);
        if ui.close_requested() {
            if self.under_way().is_none() {
                self.stop_all(); // only errors are left to read
                return;
            }
            // logging out or going down waits for the paste; the close button asks whether to stop it
            if ui.close_reason() == CloseReason::Close {
                self.asking_stop = true;
            } else {
                self.ending = true;
            }
            ui.request_frame();
        }
        if self.ending {
            self.hold(ui); // again in a window that was opened after the request
            self.held = true;
        }
        if self.asking_stop {
            return self.draw_stop(ui);
        }
        if let Some(i) = self.asking() {
            return self.draw_clash(ui, i);
        }
        ui.edge_to_edge();
        let now = sys::now_ms();
        let mut cancel = None;
        let n = self.queue.jobs.len();
        for (i, (job, about)) in self.queue.jobs.iter().zip(&self.about).enumerate() {
            let name = job.current().unwrap_or(&about.name);
            let of = format!("{} of {}", short(job.bytes_done), short(job.bytes_total));
            let at = (i == 0, i + 1 == n);
            let hit = match job.status() {
                Status::Failed(why) => ui.job_row(&about.name, None, why, &of, true, at),
                _ if job.bytes_done == 0 => ui.job_row(name, None, "Waiting", &short(job.bytes_total), false, at),
                _ => {
                    let percent = (job.bytes_done * 100 / job.bytes_total.max(1)).min(100) as i32;
                    // time left, from the rate so far
                    let spent = now.wrapping_sub(about.started.unwrap_or(now)) as u64;
                    let left = job.bytes_total.saturating_sub(job.bytes_done);
                    let time = if spent >= 1000 { duration((left * spent / job.bytes_done + 999) / 1000) } else { String::new() };
                    ui.job_row(name, Some(percent), &of, &time, false, at)
                }
            };
            if hit {
                cancel = Some(i);
            }
        }
        if let Some(i) = cancel {
            self.cancel(i);
        }
    }

    fn draw_stop(&mut self, ui: &mut Ui) {
        ui.spacer(2);
        ui.bold("Stop copying?");
        push_down(ui, 2);
        let mut none = false;
        let answer = ui.choice_footer("", &mut none, &["Stop", "Keep copying"], Last::Default);
        let escape = matches!(ui.key_pressed(), Some(k) if k.code == key::ESC || k.code == key::ENTER);
        match answer {
            Some(0) => {
                self.asking_stop = false;
                self.stop_all();
            }
            Some(_) => self.asking_stop = false,
            None if escape => self.asking_stop = false,
            None => {}
        }
        if !self.asking_stop {
            ui.request_frame();
        }
    }

    fn draw_clash(&mut self, ui: &mut Ui, i: usize) {
        let clash = match self.queue.jobs[i].status() {
            Status::Asking(c) => c.clone(),
            _ => return,
        };
        let size = |path: &str| fs::metadata(path).map(|m| if m.is_dir { String::from("--") } else { short(m.size as u64) }).unwrap_or_default();
        // the rows stand where the drawn window has them
        ui.spacer(2);
        ui.bold(&format!("Replace {}?", fs::file_name(&clash.to)));
        ui.spacer(-2);
        // the file system keeps no dates, so only the sizes tell the two apart
        ui.value_row("New", &size(&clash.from));
        ui.spacer(-2);
        ui.value_row("Existing", &size(&clash.to));
        push_down(ui, 2);
        let buttons: &[&str] = if clash.can_replace { &["Skip", "Keep both", "Replace"] } else { &["Skip", "Keep both"] };
        let mut answer = ui.choice_footer("Apply to all", &mut self.apply_all, buttons, if clash.can_replace { Last::Danger } else { Last::Plain }).map(|b| match b {
            0 => Answer::Skip,
            1 => Answer::KeepBoth,
            _ => Answer::Replace,
        });
        if matches!(ui.key_pressed(), Some(k) if k.code == key::ENTER) && answer.is_none() {
            answer = Some(Answer::KeepBoth);
        }
        if let Some(a) = answer {
            self.queue.jobs[i].answer(a, self.apply_all);
            self.apply_all = false;
            ui.request_frame();
        }
    }
}

