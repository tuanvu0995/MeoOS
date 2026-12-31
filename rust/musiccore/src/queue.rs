//! What plays now and next.
use alloc::vec::Vec;

use crate::library::SongId;
use crate::playlist::move_items;

#[derive(Clone, Copy, Debug, Default, PartialEq, Eq)]
pub enum Repeat {
    #[default]
    Off,
    All,
    One,
}

#[derive(Clone, Copy, Debug, PartialEq, Eq)]
pub(crate) struct Item {
    pub song: SongId,
    /// Place in the list without shuffle.
    pub order: u32,
}

/// The songs before the current one have been played, those after it come next. Shuffle changes the order of
/// the list once; what the user sees as "Next" is what will play.
#[derive(Clone, Debug)]
pub struct Queue {
    pub(crate) items: Vec<Item>,
    pub(crate) current: Option<usize>,
    pub(crate) shuffle: bool,
    pub(crate) repeat: Repeat,
    /// How many songs behind the current one were put there by "Play next".
    chosen: usize,
    random: u64,
}

impl Queue {
    /// `seed`: any number that differs from start to start.
    pub fn new(seed: u64) -> Queue {
        // xorshift does not work from 0
        Queue {
            items: Vec::new(),
            current: None,
            shuffle: false,
            repeat: Repeat::Off,
            chosen: 0,
            random: seed | 1,
        }
    }

    fn below(&mut self, n: usize) -> usize {
        self.random ^= self.random << 13;
        self.random ^= self.random >> 7;
        self.random ^= self.random << 17;
        ((self.random >> 16) % n.max(1) as u64) as usize
    }

    fn mix(&mut self, from: usize) {
        for i in (from + 1..self.items.len()).rev() {
            let j = from + self.below(i - from + 1);
            self.items.swap(i, j);
        }
    }

    /// Starts a new list with the song at `start`. Without one, shuffle picks the first song too.
    pub fn play(&mut self, songs: &[SongId], start: Option<usize>) -> Option<SongId> {
        self.items = songs
            .iter()
            .zip(0..)
            .map(|(&song, order)| Item { song, order })
            .collect();
        self.chosen = 0;
        self.current = (!songs.is_empty()).then(|| start.unwrap_or(0).min(songs.len() - 1));
        if self.shuffle {
            if let (Some(at), Some(_)) = (self.current, start) {
                self.items.swap(0, at);
                self.mix(1);
            } else {
                self.mix(0);
            }
            self.current = self.current.map(|_| 0);
        }
        self.current()
    }

    pub fn current(&self) -> Option<SongId> {
        self.current.map(|i| self.items[i].song)
    }

    /// The songs that follow, in the order they will play.
    pub fn upcoming(&self) -> impl ExactSizeIterator<Item = SongId> + '_ {
        self.items[self.first_upcoming()..].iter().map(|i| i.song)
    }

    fn first_upcoming(&self) -> usize {
        self.current.map_or(self.items.len(), |c| c + 1)
    }

    fn after(&self, ended: bool) -> Option<usize> {
        let at = self.current?;
        match self.repeat {
            Repeat::One if ended => Some(at),
            Repeat::Off => Some(at + 1).filter(|&i| i < self.items.len()),
            _ => Some((at + 1) % self.items.len()),
        }
    }

    /// What will play when the current song ends, so that it can be opened early for a gapless change.
    pub fn following(&self) -> Option<SongId> {
        self.after(true).map(|i| self.items[i].song)
    }

    /// Goes to the next song: `ended` when the current one has played to its end, false when the user asked.
    /// `None` at the end of the list, which then is empty.
    pub fn advance(&mut self, ended: bool) -> Option<SongId> {
        let next = self.after(ended);
        if next != self.current {
            self.chosen = self.chosen.saturating_sub(1);
        }
        self.current = next;
        if next.is_none() {
            self.items.clear();
        }
        self.current()
    }

    /// Goes back one song. At the start of the list it is the last one with "repeat all", else the first again.
    pub fn back(&mut self) -> Option<SongId> {
        let at = self.current?;
        self.chosen = 0;
        self.current = Some(match (at, self.repeat) {
            (0, Repeat::All) => self.items.len() - 1,
            (at, _) => at.saturating_sub(1),
        });
        self.current()
    }

    /// Jumps to a song of [`Queue::upcoming`].
    pub fn skip_to(&mut self, upcoming: usize) -> Option<SongId> {
        let at = self.first_upcoming() + upcoming;
        if at < self.items.len() {
            self.chosen = self.chosen.saturating_sub(upcoming + 1);
            self.current = Some(at);
        }
        self.current()
    }

    fn insert(&mut self, at: usize, songs: &[SongId]) {
        // in the list without shuffle they stand behind the same song as in this one
        let before = at.checked_sub(1).map(|i| self.items[i].order);
        let first = before.map_or(0, |o| o + 1);
        for i in self.items.iter_mut().filter(|i| i.order >= first) {
            i.order += songs.len() as u32;
        }
        let new = songs.iter().zip(first..).map(|(&song, order)| Item { song, order });
        self.items.splice(at..at, new);
    }

    /// "Play next": behind the current song and what was chosen this way before. With an empty queue it starts
    /// a new list; the result says so.
    pub fn play_next(&mut self, songs: &[SongId]) -> bool {
        if self.current.is_none() {
            self.play(songs, Some(0));
            return true;
        }
        self.insert(self.first_upcoming() + self.chosen, songs);
        self.chosen += songs.len();
        false
    }

    /// "Add to queue": at the end.
    pub fn add(&mut self, songs: &[SongId]) -> bool {
        if self.current.is_none() {
            self.play(songs, Some(0));
            return true;
        }
        let order = self.items.len() as u32;
        self.items
            .extend(songs.iter().zip(order..).map(|(&song, order)| Item { song, order }));
        false
    }

    /// Takes songs out of [`Queue::upcoming`]; `picked` in rising order.
    pub fn remove(&mut self, picked: &[usize]) {
        let first = self.first_upcoming();
        self.chosen -= picked.iter().filter(|&&i| i < self.chosen).count();
        let mut i = 0;
        self.items.retain(|_| {
            i += 1;
            i <= first || picked.binary_search(&(i - 1 - first)).is_err()
        });
        self.renumber();
    }

    /// Drags songs of [`Queue::upcoming`] to before the one that is at `to` now.
    pub fn reorder(&mut self, picked: &[usize], to: usize) {
        let first = self.first_upcoming();
        let mut upcoming = self.items.split_off(first);
        move_items(&mut upcoming, picked, to);
        self.items.append(&mut upcoming);
        self.chosen = 0;
        if !self.shuffle {
            for (i, item) in self.items.iter_mut().enumerate() {
                item.order = i as u32;
            }
        }
    }

    /// Empties [`Queue::upcoming`]. The current song plays on.
    pub fn clear(&mut self) {
        self.items.truncate(self.first_upcoming());
        self.chosen = 0;
        self.renumber();
    }

    /// Closes the holes in the unshuffled order.
    fn renumber(&mut self) {
        let mut order: Vec<usize> = (0..self.items.len()).collect();
        order.sort_by_key(|&i| self.items[i].order);
        for (new, i) in order.into_iter().enumerate() {
            self.items[i].order = new as u32;
        }
    }

    pub fn shuffle(&self) -> bool {
        self.shuffle
    }

    /// Switching on mixes what comes next, except what "Play next" chose. Switching off brings the list back in
    /// its own order around the current song.
    pub fn set_shuffle(&mut self, on: bool) {
        if on == self.shuffle {
            return;
        }
        self.shuffle = on;
        if on {
            self.mix(self.first_upcoming() + self.chosen);
        } else if let Some(at) = self.current {
            let order = self.items[at].order;
            self.items.sort_by_key(|i| i.order);
            self.current = self.items.iter().position(|i| i.order == order);
            self.chosen = 0;
        }
    }

    pub fn repeat(&self) -> Repeat {
        self.repeat
    }

    pub fn set_repeat(&mut self, repeat: Repeat) {
        self.repeat = repeat;
    }

    /// The library was made again: `to` gives the new number of a song, or `None` when it is gone. The current
    /// song must be kept by the caller if it still plays.
    pub fn renew(&mut self, mut to: impl FnMut(SongId) -> Option<SongId>) {
        let mut current = None;
        let mut items = Vec::with_capacity(self.items.len());
        for (i, item) in self.items.iter().enumerate() {
            if let Some(song) = to(item.song) {
                if Some(i) == self.current {
                    current = Some(items.len());
                }
                items.push(Item {
                    song,
                    order: item.order,
                });
            }
        }
        self.current = current;
        self.items = if current.is_some() { items } else { Vec::new() };
        self.chosen = 0;
        self.renumber();
    }
}
