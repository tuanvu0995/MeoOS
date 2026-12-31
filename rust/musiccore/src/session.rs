//! What was playing when the app ended, so that it goes on there.
use alloc::string::String;
use alloc::vec::Vec;

use crate::library::Library;
use crate::queue::{Item, Queue, Repeat};
use crate::records::{read, Writer};

const KIND: &str = "senos-music-session 1";

#[derive(Clone, Debug)]
pub struct Session {
    pub queue: Queue,
    /// Position in the current song.
    pub position_ms: u32,
    /// Percent.
    pub volume: u8,
}

impl Session {
    pub fn new(seed: u64) -> Session {
        Session {
            queue: Queue::new(seed),
            position_ms: 0,
            volume: 100,
        }
    }

    pub fn save(&self, lib: &Library) -> String {
        let q = &self.queue;
        let mut w = Writer::new(KIND);
        w.number(self.position_ms)
            .number(self.volume)
            .number(u8::from(q.shuffle))
            .number(q.repeat as u8)
            .end_record();
        for (i, item) in q.items.iter().enumerate() {
            w.text(&lib.path(item.song))
                .number(item.order)
                .number(u8::from(q.current == Some(i)))
                .end_record();
        }
        w.finish()
    }

    /// Songs that are not in `lib` are left out. Without the current song the queue is empty.
    pub fn load(data: &[u8], lib: &Library, seed: u64) -> Session {
        let mut s = Session::new(seed);
        let mut items = Vec::new();
        let mut current = None;
        let mut first = true;
        read(data, KIND, |mut f| {
            if core::mem::take(&mut first) {
                s.position_ms = f.number();
                s.volume = f.number::<u8>().min(100);
                s.queue.shuffle = f.number::<u8>() != 0;
                s.queue.repeat = match f.number::<u8>() {
                    1 => Repeat::All,
                    2 => Repeat::One,
                    _ => Repeat::Off,
                };
            } else if let Some(song) = lib.find(&f.text()) {
                let order = f.number();
                if f.number::<u8>() != 0 {
                    current = Some(items.len());
                }
                items.push(Item { song, order });
            }
        });
        if current.is_some() {
            s.queue.items = items;
            s.queue.current = current;
            // closes the holes of missing songs and repairs a damaged order
            s.queue.renew(Some);
        } else {
            s.position_ms = 0;
        }
        s
    }
}
