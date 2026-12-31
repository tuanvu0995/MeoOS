//! Memory and matching time for a generated tree: cargo run --release --example measure -- 100000
use searchcore::{search, Folders, Index, Limits, Query};
use std::time::Instant;

struct Generated(usize);

impl Folders for Generated {
    fn list(&mut self, path: &str, entry: &mut dyn FnMut(&str, bool)) {
        const W: [&str; 10] = [
            "report",
            "photo",
            "notes",
            "invoice",
            "draft",
            "song",
            "main",
            "config",
            "budget",
            "báo-cáo",
        ];
        let depth = path.matches('/').count();
        match depth {
            2 => (0..self.0 / 500).for_each(|i| entry(&format!("project-{i:03}"), true)),
            3 => (0..25).for_each(|i| entry(&format!("{}-{i}", W[i % 10]), true)),
            _ => (0..20).for_each(|i| entry(&format!("{}-{}-{i:05}.txt", W[i % 10], W[(i / 7) % 10]), false)),
        }
    }
}

fn main() {
    let files: usize = std::env::args().nth(1).and_then(|a| a.parse().ok()).unwrap_or(10_000);
    let mut index = Index::new(
        "/home/meo",
        Limits {
            entries: usize::MAX,
            name_bytes: 64 << 20,
            depth: 16,
            ..Limits::default()
        },
    );
    let mut source = Generated(files);
    while index.step(&mut source, 64) {}
    for q in ["re", "report", "bao cao", "zzz"] {
        let query = Query::new(q);
        let start = Instant::now();
        for _ in 0..20 {
            std::hint::black_box(search(&query, &[], &index, 8));
        }
        println!(
            "{} entries, query {q:?}: {:.2} ms",
            index.len(),
            start.elapsed().as_secs_f64() * 50.0
        );
    }
}
