//! Finished previews, in memory, limited in size. What is wanted now is kept before what is not.

use crate::client::Key;
use crate::protocol::{Details, Failure, Media};
use alloc::collections::BTreeMap;
use alloc::vec::Vec;
use c3pixel::Picture;

/// Most entries kept, failures included.
const ENTRIES: usize = 2048;

pub(crate) struct Entry {
    pub picture: Option<Picture>,
    /// The size of the picture in the file, upright.
    pub original: (u32, u32),
    pub media: Media,
    /// For a details request that succeeded.
    pub details: Option<Details>,
    pub failure: Option<Failure>,
}

impl Entry {
    pub fn failed(failure: Failure) -> Entry {
        Entry { picture: None, original: (0, 0), media: Media::default(), details: None, failure: Some(failure) }
    }

    fn bytes(&self) -> usize {
        let pixels = self.picture.as_ref().map_or(0, |p| p.image.pixels().len() * 4);
        let details = self.details.as_ref().map_or(0, |d| {
            let texts = [&d.taken, &d.camera, &d.lens, &d.exposure, &d.aperture, &d.iso, &d.focal, &d.position];
            texts.iter().map(|t| t.len()).sum()
        });
        pixels + details + self.media.title.len() + self.media.artist.len() + self.media.album.len()
    }
}

pub(crate) struct Cache {
    limit: usize,
    wanted: Vec<Key>,
    /// Each entry with the time it was last wanted or stored.
    entries: BTreeMap<Key, (Entry, u64)>,
    bytes: usize,
    clock: u64,
}

impl Cache {
    pub fn new(limit: usize) -> Cache {
        Cache { limit, wanted: Vec::new(), entries: BTreeMap::new(), bytes: 0, clock: 0 }
    }

    pub fn clear(&mut self) {
        self.entries.clear();
        self.bytes = 0;
    }

    pub fn want(&mut self, keys: Vec<Key>) {
        self.wanted = keys;
        for k in &self.wanted {
            if let Some((_, used)) = self.entries.get_mut(k) {
                self.clock += 1;
                *used = self.clock;
            }
        }
    }

    pub fn is_wanted(&self, key: &Key) -> bool {
        self.wanted.contains(key)
    }

    pub fn get(&self, key: &Key) -> Option<&Entry> {
        self.entries.get(key).map(|(e, _)| e)
    }

    /// The most important preview that is not there, unless those before it already fill the cache. Without
    /// that stop, a long list would push out its own beginning and be decoded over and over.
    pub fn first_missing(&self) -> Option<&Key> {
        let mut bytes = 0;
        for (n, k) in self.wanted.iter().enumerate() {
            match self.get(k) {
                Some(e) => bytes += e.bytes(),
                None => {
                    let most = usize::from(k.max_side).pow(2) * 4;
                    let fits = n == 0 || bytes + most <= self.limit && n < ENTRIES;
                    return fits.then_some(k);
                }
            }
        }
        None
    }

    pub fn put(&mut self, key: Key, entry: Entry) {
        self.clock += 1;
        self.bytes += entry.bytes();
        if let Some((old, _)) = self.entries.insert(key.clone(), (entry, self.clock)) {
            self.bytes -= old.bytes();
        }
        if self.bytes > self.limit || self.entries.len() > ENTRIES {
            self.evict(&key);
        }
    }

    /// Drop entries until the cache is within its size: first those that are not wanted, the longest unused
    /// first, then wanted ones from the end of the list. `keep` stays.
    fn evict(&mut self, keep: &Key) {
        let mut rank: BTreeMap<&Key, usize> = BTreeMap::new();
        for (n, k) in self.wanted.iter().enumerate() {
            rank.entry(k).or_insert(n);
        }
        let mut order: Vec<(usize, u64, Key)> = self
            .entries
            .iter()
            .filter(|(k, _)| *k != keep)
            .map(|(k, (_, used))| (rank.get(k).copied().unwrap_or(usize::MAX), u64::MAX - used, k.clone()))
            .collect();
        order.sort();
        while self.bytes > self.limit || self.entries.len() > ENTRIES {
            let Some((_, _, k)) = order.pop() else { break };
            self.bytes -= self.entries.remove(&k).map_or(0, |(e, _)| e.bytes());
        }
    }
}
