//! TEST PROGRAM, built by tools/proc-test.py for aarch64-unknown-linux-musl: ordinary `std` code, nothing of
//! MeoOS. Prints one line per check and "linux-probe: all passed".

mod ipc;

use std::collections::HashMap;
use std::io::{Read, Seek, SeekFrom, Write};
use std::sync::{mpsc, Arc, Barrier, Condvar, Mutex};
use std::time::{Duration, Instant, SystemTime};
use std::{env, fs, process};

fn check(failed: &mut u32, what: &str, ok: bool) {
    println!("  {} {what}", if ok { "ok  " } else { "FAIL" });
    *failed += u32::from(!ok);
}

fn file(path: &str) -> std::io::Result<bool> {
    let mut f = fs::File::create(path)?;
    f.write_all(b"one two three")?;
    drop(f);
    let mut f = fs::File::open(path)?;
    f.seek(SeekFrom::Start(4))?;
    let mut text = String::new();
    f.read_to_string(&mut text)?;
    let size = fs::metadata(path)?.len();
    fs::remove_file(path)?;
    Ok(text == "two three" && size == 13 && fs::metadata(path).is_err())
}

/// A new file or folder has the mode asked for, less the umask of 022; setuid is dropped, and the handle that
/// created a read-only file can still write.
fn modes(dir: &str) -> std::io::Result<bool> {
    use std::os::unix::fs::{DirBuilderExt, OpenOptionsExt, PermissionsExt};
    let path = |name: &str| format!("{dir}/linux-probe-{name}");
    let mode = |p: &str| fs::metadata(p).map(|m| m.permissions().mode() & 0o7777);
    let create = |p: &str, m: u32| fs::OpenOptions::new().write(true).create_new(true).mode(m).open(p);
    let (private, read_only, setuid, folder) = (path("private"), path("readonly"), path("setuid"), path("folder"));
    create(&private, 0o600)?.write_all(b"x")?;
    fs::OpenOptions::new().append(true).open(&private)?.write_all(b"y")?;
    let mut held = create(&read_only, 0o400)?;
    held.write_all(b"written")?;
    drop(held);
    create(&setuid, 0o4755)?;
    fs::DirBuilder::new().mode(0o777).create(&folder)?;
    let ok = mode(&private)? == 0o600
        && mode(&read_only)? == 0o400
        && fs::read(&read_only)? == b"written"
        && mode(&setuid)? == 0o755
        && mode(&folder)? == 0o755;
    for p in [&private, &read_only, &setuid] {
        fs::remove_file(p)?;
    }
    fs::remove_dir(&folder)?;
    Ok(ok)
}

/// std's threads and what is built on them: clone, futex and thread-local storage underneath.
fn threads(failed: &mut u32) {
    thread_local!(static MINE: std::cell::Cell<u64> = const { std::cell::Cell::new(7) });
    let cores = std::thread::available_parallelism().map_or(0, |n| n.get());
    check(failed, "available parallelism", cores >= 1);

    let total = Arc::new(Mutex::new(0u64));
    let workers: Vec<_> = (0..8u64)
        .map(|i| {
            let total = total.clone();
            std::thread::spawn(move || {
                let fresh = MINE.with(|c| c.replace(i)) == 7;
                for _ in 0..10_000 {
                    *total.lock().unwrap() += 1;
                }
                fresh && MINE.with(|c| c.get()) == i
            })
        })
        .collect();
    let own = workers.into_iter().all(|w| w.join().unwrap_or(false));
    check(failed, "8 threads, a mutex counted 80000 times", *total.lock().unwrap() == 80_000);
    check(failed, "each thread has its own thread-locals", own && MINE.with(|c| c.get()) == 7);

    let (send, receive) = mpsc::channel();
    let mut sum = 0;
    std::thread::scope(|s| {
        for part in 0..4u64 {
            let send = send.clone();
            s.spawn(move || (0..1000).for_each(|i| send.send(part * 1000 + i).unwrap()));
        }
        drop(send);
        sum = receive.iter().sum::<u64>();
    });
    check(failed, "scoped threads and a channel", sum == 3999 * 4000 / 2);

    const ROUNDS: u32 = 100_000;
    let pair = Arc::new((Mutex::new(0u32), Condvar::new()));
    let play = |me: u32, pair: &(Mutex<u32>, Condvar)| {
        let (turn, moved) = pair;
        let mut t = turn.lock().unwrap();
        for _ in 0..ROUNDS {
            while *t % 2 != me {
                t = moved.wait(t).unwrap();
            }
            *t += 1;
            moved.notify_one();
        }
    };
    let start = Instant::now();
    std::thread::scope(|s| {
        s.spawn(|| play(1, &pair));
        play(0, &pair);
    });
    println!("     {} ms", start.elapsed().as_millis());
    check(failed, "100000 rounds of condition variable ping-pong", *pair.0.lock().unwrap() == 2 * ROUNDS);

    let done = (0..1000).filter(|&i| std::thread::spawn(move || i).join().ok() == Some(i)).count();
    check(failed, "1000 threads of the default stack size, one after another", done == 1000);

    let gate = Arc::new(Barrier::new(201));
    let many: Vec<_> = (0..200)
        .filter_map(|_| {
            let gate = gate.clone();
            std::thread::Builder::new().spawn(move || gate.wait().is_leader()).ok()
        })
        .collect();
    let started = many.len();
    if started == 200 {
        gate.wait();
        check(failed, "200 threads at a barrier", many.into_iter().all(|t| t.join().is_ok()));
    } else {
        check(failed, "200 threads at once", false);
    }
}

fn main() {
    let mut failed = 0;
    let args: Vec<String> = env::args().collect();
    check(&mut failed, "arguments", args.len() == 3 && args[1] == "one" && args[2] == "two words");
    check(&mut failed, "environment", env::var("USER").is_ok_and(|u| !u.is_empty()) && env::var("PATH").is_ok());
    // a program that is not part of the system may write its own data folder
    let dir = env::var("C3_APPDATA").unwrap_or_else(|_| String::from("/tmp"));
    let wrote = file(&format!("{dir}/linux-probe.txt"));
    if let Err(e) = &wrote {
        println!("  file: {e}");
    }
    check(&mut failed, "write, seek, read, size and remove of a file", wrote.unwrap_or(false));
    let modes = modes(&dir);
    if let Err(e) = &modes {
        println!("  modes: {e}");
    }
    check(&mut failed, "new files and folders get the mode asked for", modes.unwrap_or(false));
    let start = Instant::now();
    std::thread::sleep(Duration::from_millis(30));
    let slept = start.elapsed();
    check(&mut failed, "monotonic time and sleep", slept >= Duration::from_millis(30) && slept < Duration::from_secs(5));
    check(&mut failed, "wall clock", SystemTime::now().duration_since(SystemTime::UNIX_EPOCH).is_ok());
    let mut map = HashMap::new(); // its hasher asks the kernel for random bytes
    for i in 0..100_000u64 {
        map.insert(i, i * i);
    }
    check(&mut failed, "a large map on the heap", map.len() == 100_000 && map[&999] == 998_001);
    thread_local!(static COUNT: std::cell::Cell<u32> = const { std::cell::Cell::new(5) });
    check(&mut failed, "thread-local storage", COUNT.with(|c| c.replace(6) == 5 && c.get() == 6));
    check(&mut failed, "a Unix socket pair between two threads", ipc::socket_pair().unwrap_or(false));
    check(&mut failed, "process id", process::id() > 0);
    threads(&mut failed);
    if failed == 0 {
        println!("linux-probe: all passed");
    }
    process::exit(i32::from(failed != 0));
}
