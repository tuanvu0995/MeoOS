//! Work that takes long (a server, a download, an administrator's answer) in a thread of its own, so that the
//! window goes on drawing: a frame asks whether it has ended, and how far a download is.

use alloc::sync::Arc;
use core::sync::atomic::{AtomicBool, AtomicU64, Ordering};
use meokit::sync::Mutex;
use meokit::thread::{self, JoinHandle};

struct Shared<T> {
    result: Mutex<Option<T>>,
    done: AtomicU64,
    total: AtomicU64,
    stop: AtomicBool,
}

/// What the work is given to say how far it is: `report` is the progress callback of pkgcore, and answers false
/// once the window does not want the result any more.
pub struct Meter<T>(Arc<Shared<T>>);

impl<T> Meter<T> {
    pub fn report(&self, done: u64, total: u64) -> bool {
        self.0.done.store(done, Ordering::Relaxed);
        self.0.total.store(total, Ordering::Relaxed);
        meokit::ui::wake_windows();
        !self.0.stop.load(Ordering::Relaxed)
    }
}

pub struct Task<T> {
    shared: Arc<Shared<T>>,
    thread: Option<JoinHandle>,
}

impl<T: Send + 'static> Task<T> {
    /// Start `work`; None if no thread can be made.
    pub fn start(work: impl FnOnce(&Meter<T>) -> T + Send + 'static) -> Option<Task<T>> {
        let shared = Arc::new(Shared { result: Mutex::new(None), done: AtomicU64::new(0), total: AtomicU64::new(0),
                                       stop: AtomicBool::new(false) });
        let meter = Meter(shared.clone());
        let thread = thread::spawn(move || {
            let result = work(&meter);
            *meter.0.result.lock() = Some(result);
            meokit::ui::wake_windows();
        })
        .ok()?;
        Some(Task { shared, thread: Some(thread) })
    }
}

impl<T> Task<T> {
    /// The result, once the work has ended.
    pub fn take(&mut self) -> Option<T> {
        let result = self.shared.result.lock().take();
        if result.is_some() {
            self.thread.take();                 // ended: joined at once
        }
        result
    }

    /// Bytes downloaded so far, and in all; 0 of 0 before a download starts.
    pub fn progress(&self) -> (u64, u64) {
        (self.shared.done.load(Ordering::Relaxed), self.shared.total.load(Ordering::Relaxed))
    }
}

impl<T> Drop for Task<T> {
    /// A download stops at its next piece; the thread is waited for.
    fn drop(&mut self) {
        self.shared.stop.store(true, Ordering::Relaxed);
    }
}
