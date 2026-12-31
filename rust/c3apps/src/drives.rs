//! The drives, asked of the system (the rules of the list are crate::drives_rules), and being told when there
//! is something new to ask about.
//!
//! Asking can take as long as a disk takes: partition tables are read, and a volume whose disk was pulled may be
//! unmounted inside the call, while transfers to it time out. So a thread of its own asks (`Asking`), and the
//! window only takes over what it answers.

use crate::drives_rules::{self as rules, Drive};
use alloc::collections::BTreeMap;
use alloc::string::String;
use alloc::sync::Arc;
use alloc::vec::Vec;
use core::sync::atomic::{AtomicU32, Ordering};
use meokit::sync::Mutex;
use meokit::{disks, fs, thread, ui};

/// Where the system mounts other volumes, and reports disks that come and go.
const VOLUMES_DIR: &str = "/volumes";

static CHANGES: AtomicU32 = AtomicU32::new(0);

/// Watch for volumes and disks in a thread that runs as long as the program. Where it cannot start, the list is
/// still read when the window gets the focus.
pub fn watch() {
    let Some(watch) = fs::FolderWatch::new(VOLUMES_DIR) else { return };
    let started = thread::spawn(move || {
        while watch.wait() {
            CHANGES.fetch_add(1, Ordering::Release);
            ui::wake_windows();
        }
    });
    // dropping the handle would wait for a thread that never ends
    if let Ok(handle) = started {
        core::mem::forget(handle);
    }
}

/// Moves when a disk or a volume came or went.
pub fn changes() -> u32 {
    CHANGES.load(Ordering::Acquire)
}

type Labels = BTreeMap<(u32, u32), String>;

/// What one question brought back.
pub struct Answer {
    pub list: Vec<Drive>,
    /// 0, or the errno of the mount that was asked for.
    pub mounted: i32,
    asked_mount: bool,
    labels: Labels,
}

struct Running {
    answer: Arc<Mutex<Option<Answer>>>,
    _thread: thread::JoinHandle,
}

/// The questions about the drives, one at a time.
#[derive(Default)]
pub struct Asking {
    labels: Labels,
    running: Option<Running>,
    /// An answer got where no thread could be started.
    ready: Option<Answer>,
    /// Ask again when the running one has answered: something changed while it ran.
    again: bool,
    mount: Option<(u32, u32)>,
}

impl Asking {
    /// Read the list; with a question under way, once more after it.
    pub fn ask(&mut self) {
        if self.running.is_some() {
            self.again = true;
        } else {
            self.start();
        }
    }

    /// Mount a volume and read the list; false while another mount waits.
    pub fn mount(&mut self, key: (u32, u32)) -> bool {
        if self.mount.is_some() {
            return false;
        }
        self.mount = Some(key);
        self.ask();
        true
    }

    /// Is an answer still to come?
    pub fn pending(&self) -> bool {
        self.running.is_some() || self.ready.is_some()
    }

    fn start(&mut self) {
        let mount = self.mount;
        let mut labels = self.labels.clone();
        let answer = Arc::new(Mutex::new(None));
        let told = answer.clone();
        let work = move || {
            let got = question(mount, &mut labels);
            *told.lock() = Some(got);
            ui::wake_windows();
        };
        match thread::spawn(work) {
            Ok(thread) => self.running = Some(Running { answer, _thread: thread }),
            Err(_) => self.ready = Some(question(mount, &mut self.labels.clone())),
        }
    }

    /// The answer that has come, and whether it is that of the mount asked for.
    pub fn take(&mut self) -> Option<(Answer, Option<(u32, u32)>)> {
        let answer = match self.ready.take() {
            Some(answer) => answer,
            None => {
                let answer = self.running.as_ref()?.answer.lock().take()?;
                self.running = None; // the thread has nothing left to do: this does not wait
                answer
            }
        };
        self.labels.clone_from(&answer.labels);
        // a mount asked for while this question ran is in the next one
        let mounted = if answer.asked_mount { self.mount.take() } else { None };
        if core::mem::take(&mut self.again) || self.mount.is_some() {
            self.start();
        }
        Some((answer, mounted))
    }
}

fn question(mount: Option<(u32, u32)>, labels: &mut Labels) -> Answer {
    let mounted = mount.map_or(0, |(disk, part)| disks::mount(disk, part).err().unwrap_or(0));
    let list = read(labels);
    Answer { list, mounted, asked_mount: mount.is_some(), labels: labels.clone() }
}

/// The rows as the system has them now.
fn read(labels: &mut BTreeMap<(u32, u32), String>) -> Vec<Drive> {
    let volumes: Vec<rules::Volume> = disks::volumes().into_iter().map(|v| rules::Volume { disk: v.disk, part: v.part, at: v.at, readonly: v.readonly }).collect();
    let disks: Vec<rules::Disk> = disks::list()
        .into_iter()
        .filter(|d| !d.system)
        .map(|d| {
            let mountable = if d.external && !d.ejected {
                disks::parts(d.id).unwrap_or_default().into_iter().filter(|p| p.mountable).map(|p| (p.number, p.name)).collect()
            } else {
                Vec::new()
            };
            let name = if d.model.is_empty() { d.name } else { d.model };
            rules::Disk { id: d.id, external: d.external, ejected: d.ejected, name, mountable }
        })
        .collect();
    rules::rows(&disks, &volumes, labels)
}
