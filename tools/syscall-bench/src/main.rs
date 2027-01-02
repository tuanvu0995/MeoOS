//! Cost of Linux system calls (docs/kernel/syscall-performance.md). Ordinary `std` code and raw system calls, nothing
//! of MeoOS: the same file runs on MeoOS and on Linux, and tools/syscall-bench.py compares the two.
//!
//! usage: syscall-bench [--quick] [--list] [--dir DIR] [filter ...]
//!
//! Output, one line per case:
//!   bench case=<name> unit=ns|MB/s median=<x> p99=<x> best=<x> samples=<n> batch=<n>
//!   bench case=<name> status=unsupported errno=<n>
//! `p99` is the slow end: 99 % of the samples were at least this good.

mod cases;
mod measure;
mod sys;

use std::{env, process};

fn main() {
    let args: Vec<String> = env::args().collect();
    let mut config = measure::Config::default();
    let (mut list, mut filters) = (false, Vec::new());
    let mut rest = args.iter().skip(1);
    while let Some(arg) = rest.next() {
        match arg.as_str() {
            "--exit" => process::exit(0), // the child of the process start cases
            "--quick" => config.quick = true,
            "--list" => list = true,
            "--dir" => config.dir = rest.next().cloned().unwrap_or_else(|| usage()),
            a if a.starts_with('-') => usage(),
            a => filters.push(a.to_string()),
        }
    }
    config.program = args[0].clone();

    if !list {
        measure::header();
    }
    let mut run = 0;
    for case in cases::ALL {
        if !filters.is_empty() && !filters.iter().any(|f| case.name.contains(f.as_str())) {
            continue;
        }
        if list {
            println!("{}", case.name);
            continue;
        }
        match (case.run)(&config) {
            Ok(result) => result.print(case.name),
            Err(errno) => println!("bench case={} status=unsupported errno={errno}", case.name),
        }
        run += 1;
    }
    if !list {
        println!("bench-done cases={run}");
    }
}

fn usage() -> ! {
    eprintln!("usage: syscall-bench [--quick] [--list] [--dir DIR] [filter ...]");
    process::exit(2)
}
