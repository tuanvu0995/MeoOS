//! Host test of rust/meokit/src/fs.rs (run by tools/test-input.sh): the system calls it makes are answered here
//! from a temporary folder of the host, links and all, so that what it removes, copies and reads can be checked
//! on real files. A call that no test makes panics.
extern crate alloc;
#[path = "../sdk/rust/meokit/src/entryname.rs"]
pub mod entryname;
#[path = "../sdk/rust/meokit/src/filekind.rs"]
pub mod filekind;
#[path = "../sdk/rust/meokit/src/partname.rs"]
pub mod partname;
#[path = "../sdk/rust/meokit/src/pathparts.rs"]
pub mod pathparts;
pub mod sys {
    pub fn sleep_ms(_: u32) {}
}
#[path = "../sdk/rust/meokit/src/fs.rs"]
mod fs;

use std::collections::BTreeMap;
use std::ffi::{c_char, c_void, CStr};
use std::fs as host;
use std::io::{Read, Write};
use std::os::unix::fs::{symlink, MetadataExt, PermissionsExt};
use std::path::{Path, PathBuf};
use std::sync::atomic::{AtomicBool, Ordering};
use std::sync::Mutex;

/// The system calls as the host answers them.
mod kernel {
    use super::*;

    const EIO: i32 = -5;
    const ELOOP: i32 = -40;

    /// `struct vstat` and `struct vdirent` of include/vfs.h.
    #[repr(C)]
    pub struct VStat {
        size: u64,
        times: [i64; 3],
        nanos: [u32; 3],
        kind: u8,
        uid: u16,
        gid: u16,
        mode: u16,
    }
    #[repr(C)]
    pub struct VDirent {
        name: [u8; 256],
        size: u64,
        kind: u8,
        uid: u16,
        gid: u16,
        mode: u16,
    }

    enum Handle {
        File(host::File),
        Folder(PathBuf, Vec<String>, usize),
    }
    static OPEN: Mutex<Vec<Option<Handle>>> = Mutex::new(Vec::new());

    /// Who the tests run as: an ordinary user, whose new files are their own.
    pub const ME: u16 = 1000;
    /// Answer as a file system without file numbers does: a system call then says 1 for every file.
    pub static NO_NUMBERS: AtomicBool = AtomicBool::new(false);
    /// Owner and group of the files that are not the user's own, by inode.
    pub static OWNERS: Mutex<BTreeMap<u64, (u16, u16)>> = Mutex::new(BTreeMap::new());
    fn owner_of(m: &host::Metadata) -> (u16, u16) {
        OWNERS.lock().unwrap().get(&m.ino()).copied().unwrap_or((ME, ME))
    }

    fn keep(h: Handle) -> i32 {
        let mut open = OPEN.lock().unwrap();
        open.push(Some(h));
        open.len() as i32 - 1
    }
    fn with<T>(fd: i32, f: impl FnOnce(&mut Handle) -> T) -> T {
        f(OPEN.lock().unwrap()[fd as usize].as_mut().unwrap())
    }
    fn errno(e: std::io::Error) -> i32 {
        e.raw_os_error().map_or(EIO, |n| -n)
    }
    unsafe fn path(p: *const c_char) -> PathBuf {
        PathBuf::from(CStr::from_ptr(p).to_str().unwrap())
    }
    unsafe fn at(dir: i32, name: *const c_char) -> PathBuf {
        let folder = with(dir, |h| match h {
            Handle::Folder(p, ..) => p.clone(),
            Handle::File(_) => panic!("not a folder"),
        });
        folder.join(path(name))
    }
    fn kind(m: &host::Metadata) -> u8 {
        if m.is_symlink() {
            4
        } else if m.is_dir() {
            2
        } else {
            1
        }
    }
    unsafe fn fill(m: std::io::Result<host::Metadata>, st: *mut VStat) -> i32 {
        match m {
            Ok(m) => {
                *st = VStat { size: m.len(), times: [0; 3], nanos: [0; 3], kind: kind(&m), uid: owner_of(&m).0, gid: owner_of(&m).1, mode: (m.mode() & 0o7777) as u16 };
                0
            }
            Err(e) => errno(e),
        }
    }
    fn open_path(p: &Path, flags: i32) -> i32 {
        let write = flags & 2 != 0;
        let mut o = host::OpenOptions::new();
        o.read(flags & 1 != 0 || !write).write(write).append(flags & 16 != 0).truncate(flags & 8 != 0);
        o.create(flags & 4 != 0).create_new(flags & 32 != 0);
        match o.open(p) {
            Ok(f) => keep(Handle::File(f)),
            Err(e) => errno(e),
        }
    }
    fn is_link(p: &Path) -> bool {
        p.symlink_metadata().is_ok_and(|m| m.is_symlink())
    }

    #[no_mangle]
    unsafe extern "C" fn vfs_stat(p: *const c_char, st: *mut VStat) -> i32 {
        fill(host::symlink_metadata(path(p)), st)
    }
    #[no_mangle]
    unsafe extern "C" fn vfs_stat_follow(p: *const c_char, st: *mut VStat) -> i32 {
        fill(host::metadata(path(p)), st)
    }
    #[no_mangle]
    unsafe extern "C" fn vfs_fstat(fd: i32, st: *mut VStat) -> i32 {
        with(fd, |h| match h {
            Handle::File(f) => fill(f.metadata(), st),
            Handle::Folder(p, ..) => fill(host::metadata(p), st),
        })
    }
    #[no_mangle]
    unsafe extern "C" fn vfs_fstat_ino(fd: i32, st: *mut VStat, ino: *mut u64) -> i32 {
        with(fd, |h| match h {
            Handle::File(f) => {
                *ino = if NO_NUMBERS.load(Ordering::Relaxed) { 1 } else { f.metadata().map_or(0, |m| m.ino()) };
                fill(f.metadata(), st)
            }
            Handle::Folder(..) => EIO,
        })
    }
    #[no_mangle]
    unsafe extern "C" fn vfs_open(p: *const c_char, flags: i32) -> i32 {
        open_path(&path(p), flags)
    }
    #[no_mangle]
    unsafe extern "C" fn vfs_open_nofollow(p: *const c_char, flags: i32) -> i32 {
        let p = path(p);
        if is_link(&p) {
            ELOOP
        } else {
            open_path(&p, flags)
        }
    }
    #[no_mangle]
    unsafe extern "C" fn vfs_read(fd: i32, buf: *mut c_void, n: u32) -> i32 {
        let buf = std::slice::from_raw_parts_mut(buf as *mut u8, n as usize);
        with(fd, |h| match h {
            Handle::File(f) => f.read(buf).map_or_else(errno, |n| n as i32),
            Handle::Folder(..) => EIO,
        })
    }
    #[no_mangle]
    unsafe extern "C" fn vfs_write(fd: i32, buf: *const c_void, n: u32) -> i32 {
        let buf = std::slice::from_raw_parts(buf as *const u8, n as usize);
        with(fd, |h| match h {
            Handle::File(f) => f.write(buf).map_or_else(errno, |n| n as i32),
            Handle::Folder(..) => EIO,
        })
    }
    #[no_mangle]
    extern "C" fn vfs_close(fd: i32) -> i32 {
        OPEN.lock().unwrap()[fd as usize] = None;
        0
    }
    #[no_mangle]
    unsafe extern "C" fn vfs_mkdir(p: *const c_char) -> i32 {
        host::create_dir(path(p)).map_or_else(errno, |()| 0)
    }
    fn remove_path(p: &Path) -> i32 {
        let dir = p.symlink_metadata().is_ok_and(|m| m.is_dir());
        let done = if dir { host::remove_dir(p) } else { host::remove_file(p) };
        done.map_or_else(errno, |()| 0)
    }
    #[no_mangle]
    unsafe extern "C" fn vfs_remove(p: *const c_char) -> i32 {
        remove_path(&path(p))
    }
    fn open_folder(p: PathBuf) -> i32 {
        if is_link(&p) {
            return ELOOP;
        }
        match host::read_dir(&p) {
            Ok(list) => {
                let names = list.map(|e| e.unwrap().file_name().into_string().unwrap()).collect();
                keep(Handle::Folder(p, names, 0))
            }
            Err(e) => errno(e),
        }
    }
    #[no_mangle]
    unsafe extern "C" fn vfs_opendir(p: *const c_char) -> i32 {
        open_folder(path(p))
    }
    #[no_mangle]
    unsafe extern "C" fn vfs_folder_open(p: *const c_char) -> i32 {
        open_folder(path(p))
    }
    #[no_mangle]
    unsafe extern "C" fn vfs_folder_open_at(dir: i32, name: *const c_char) -> i32 {
        open_folder(at(dir, name))
    }
    #[no_mangle]
    extern "C" fn vfs_fchmod(fd: i32, mode: u16) -> i32 {
        with(fd, |h| match h {
            Handle::File(f) => f.set_permissions(host::Permissions::from_mode(mode.into())).map_or_else(errno, |()| 0),
            Handle::Folder(..) => EIO,
        })
    }
    // the rule of may_chown() in fs/vfs.c: the user stays, the group is one's own or the one there is
    #[no_mangle]
    extern "C" fn vfs_fchown(fd: i32, uid: u16, gid: u16) -> i32 {
        with(fd, |h| match h {
            Handle::File(f) => {
                let m = f.metadata().unwrap();
                let (user, group) = owner_of(&m);
                if user != ME || uid != user || (gid != ME && gid != group) {
                    return -13;
                }
                OWNERS.lock().unwrap().insert(m.ino(), (uid, gid));
                0
            }
            Handle::Folder(..) => EIO,
        })
    }
    #[no_mangle]
    unsafe extern "C" fn vfs_rename(from: *const c_char, to: *const c_char) -> i32 {
        host::rename(path(from), path(to)).map_or_else(errno, |()| 0)
    }
    #[no_mangle]
    extern "C" fn vfs_fsync(_fd: i32) -> i32 {
        0
    }
    #[no_mangle]
    extern "C" fn vfs_folder_again(dir: i32) -> i32 {
        let folder = with(dir, |h| match h {
            Handle::Folder(p, ..) => p.clone(),
            Handle::File(_) => panic!("not a folder"),
        });
        open_folder(folder)
    }
    #[no_mangle]
    unsafe extern "C" fn vfs_stat_at(dir: i32, name: *const c_char, st: *mut VStat) -> i32 {
        fill(host::symlink_metadata(at(dir, name)), st)
    }
    #[no_mangle]
    unsafe extern "C" fn vfs_remove_at(dir: i32, name: *const c_char, _is_dir: i32) -> i32 {
        remove_path(&at(dir, name))
    }
    unsafe fn next(fd: i32, de: *mut VDirent) -> i32 {
        let entry = with(fd, |h| match h {
            Handle::Folder(p, names, at) => names.get(*at).map(|name| {
                *at += 1;
                (name.clone(), p.join(name).symlink_metadata().unwrap())
            }),
            Handle::File(_) => None,
        });
        let Some((name, m)) = entry else { return 0 };
        *de = VDirent { name: [0; 256], size: m.len(), kind: kind(&m), uid: 0, gid: 0, mode: (m.mode() & 0o7777) as u16 };
        (&mut (*de).name)[..name.len()].copy_from_slice(name.as_bytes());
        1
    }
    #[no_mangle]
    unsafe extern "C" fn vfs_readdir(fd: i32, de: *mut VDirent) -> i32 {
        next(fd, de)
    }
    #[no_mangle]
    unsafe extern "C" fn vfs_folder_read(dir: i32, entries: *mut VDirent, max: i32) -> i32 {
        let mut n = 0;
        while n < max && next(dir, entries.add(n as usize)) == 1 {
            n += 1;
        }
        n
    }
    #[no_mangle]
    unsafe extern "C" fn vfs_real_path(p: *const c_char, out: *mut u8, max: i32, _write: i32) -> i32 {
        match host::canonicalize(path(p)) {
            Ok(real) => {
                let real = real.to_str().unwrap();
                assert!(real.len() < max as usize);
                std::ptr::copy_nonoverlapping(real.as_ptr(), out, real.len());
                *out.add(real.len()) = 0;
                real.len() as i32 + 1
            }
            Err(e) => errno(e),
        }
    }

    macro_rules! unused {
        ($($name:ident)*) => { $( #[no_mangle] extern "C" fn $name() -> i32 { panic!(stringify!($name)) } )* };
    }
    unused!(vfs_getcwd vfs_chdir vfs_trash vfs_chmod vfs_create_new vfs_statfs vfs_strerror
            vfs_link_text vfs_open_at vfs_mkdir_at vfs_rename_at
            vfs_link_text_at);
}

/// An empty folder for one test, by its real path.
fn scratch(name: &str) -> String {
    let dir = std::env::temp_dir().join(format!("meokit-fs-{}-{name}", std::process::id()));
    let _ = host::remove_dir_all(&dir);
    host::create_dir_all(&dir).unwrap();
    host::canonicalize(dir).unwrap().to_str().unwrap().into()
}

/// Every file, folder and link below `root`, with its content.
fn tree(root: &str) -> BTreeMap<String, String> {
    fn walk(root: &Path, dir: &Path, out: &mut BTreeMap<String, String>) {
        for e in host::read_dir(dir).unwrap() {
            let p = e.unwrap().path();
            let m = p.symlink_metadata().unwrap();
            let content = if m.is_symlink() {
                format!("-> {}", host::read_link(&p).unwrap().display())
            } else if m.is_dir() {
                walk(root, &p, out);
                "folder".into()
            } else {
                host::read_to_string(&p).unwrap()
            };
            out.insert(p.strip_prefix(root).unwrap().display().to_string(), content);
        }
    }
    let mut out = BTreeMap::new();
    walk(Path::new(root), Path::new(root), &mut out);
    out
}

/// A tree in which a wrong split or join of "t/sub" hits a neighbour.
fn neighbours(name: &str) -> String {
    let d = scratch(name);
    host::create_dir_all(format!("{d}/t/sub")).unwrap();
    host::create_dir_all(format!("{d}/away")).unwrap();
    for f in ["t/a", "t/sub/b", "ta", "tsub", ".a", "a", "away/kept"] {
        host::write(format!("{d}/{f}"), f).unwrap();
    }
    symlink("../away", format!("{d}/t/out")).unwrap();
    d
}

/// Every entry that is not `gone` or below it is as it was.
fn only_gone(before: &BTreeMap<String, String>, root: &str, gone: &str) {
    let mut want = before.clone();
    want.retain(|p, _| p != gone && !p.starts_with(&format!("{gone}/")));
    assert_eq!(tree(root), want, "{gone}");
}

#[test]
fn remove_all_removes_what_is_named_and_nothing_beside_it() {
    for (named, gone) in [("t", "t"), ("t/", "t"), ("t/sub//", "t/sub"), ("t/out", "t/out"), ("t/out/", "t/out"), ("a", "a")] {
        let d = neighbours("remove");
        let before = tree(&d);
        fs::remove_all(&format!("{d}/{named}")).unwrap();
        only_gone(&before, &d, gone);
    }
    let d = neighbours("remove-dots");
    let before = tree(&d);
    for named in ["t/.", "t/..", "t/out/.", "t/out/.."] {
        assert!(fs::remove_all(&format!("{d}/{named}")).is_err(), "{named}");
    }
    assert_eq!(tree(&d), before);
    // a bare name is in the working folder, not in "/" (no other test here uses relative paths)
    let was = std::env::current_dir().unwrap();
    std::env::set_current_dir(&d).unwrap();
    fs::remove_all("t").unwrap();
    std::env::set_current_dir(was).unwrap();
    only_gone(&before, &d, "t");
}

#[test]
fn a_file_is_never_copied_over_itself() {
    let d = neighbours("itself");
    symlink("a", format!("{d}/to-a")).unwrap();
    let before = tree(&d);
    for from in ["a", "to-a"] {
        assert!(fs::copy_file(&format!("{d}/{from}"), &format!("{d}/a")).is_err(), "{from}");
        assert!(fs::FileCopy::start(&format!("{d}/{from}"), &format!("{d}/a")).is_err(), "{from}");
    }
    assert_eq!(tree(&d), before);
}

/// Copies as the Desktop moves: the source goes only after a copy that ended well.
fn paste_then_remove(from: &str, to: &str) -> fs::Result<()> {
    let mut job = fs::TreeCopy::new();
    job.add(from, to)?;
    assert!(!job.is_empty(), "a job with something to say ends before it is run");
    while !job.step()? {}
    fs::remove_all(from)
}

#[test]
fn a_copy_that_left_a_link_out_does_not_end_as_done() {
    for from in ["t", "t/out"] {
        let d = neighbours("tree-copy");
        let before = tree(&d);
        let done = paste_then_remove(&format!("{d}/{from}"), &format!("{d}/copy"));
        assert!(done.is_err_and(|e| e.is_link()), "{from}");
        let after = tree(&d);
        assert!(before.iter().all(|(p, c)| after.get(p) == Some(c)), "{from}: the source is as it was");
    }
}

#[test]
fn a_read_through_a_link_takes_the_size_of_the_file() {
    let d = scratch("read");
    host::write(format!("{d}/big"), vec![b'x'; 100_000]).unwrap();
    symlink("big", format!("{d}/l")).unwrap();
    let data = fs::read_with_room(&format!("{d}/l"), 200_000, 1000).unwrap();
    assert_eq!(data.len(), 100_000);
    assert!((101_000..102_000).contains(&data.capacity()), "one buffer of the file and the room: {}", data.capacity());
    assert!(fs::read_with_room(&format!("{d}/l"), 50_000, 0).is_err());
}

/// Saves over a file that belongs to `owner`, and says what has its name afterwards: (content, owner, mode).
fn save_over(name: &str, mode: u32, owner: (u16, u16)) -> (fs::Result<()>, String, (u16, u16), u32) {
    let file = format!("{}/f", scratch(name));
    host::write(&file, "old").unwrap();
    host::set_permissions(&file, host::Permissions::from_mode(mode)).unwrap();
    kernel::OWNERS.lock().unwrap().insert(host::metadata(&file).unwrap().ino(), owner);
    let done = fs::save(&file, b"new");
    let m = host::metadata(&file).unwrap();
    let now = kernel::OWNERS.lock().unwrap().get(&m.ino()).copied().unwrap_or((kernel::ME, kernel::ME));
    (done, host::read_to_string(&file).unwrap(), now, m.mode() & 0o777)
}

#[test]
fn a_group_that_cannot_be_kept_does_not_stop_a_save_and_gives_nobody_more() {
    const ME: u16 = kernel::ME;
    // the group stays: nothing changes
    assert_eq!(save_over("own", 0o664, (ME, ME)), (Ok(()), "new".into(), (ME, ME), 0o664));
    // a foreign group: the file gets one's own, with no more than the others have, and they no more than it had
    for (was, is) in [(0o664, 0o644), (0o660, 0o600), (0o644, 0o644), (0o640, 0o600), (0o604, 0o600), (0o666, 0o666)] {
        assert_eq!(save_over("group", was, (ME, 0)), (Ok(()), "new".into(), (ME, ME), is), "{was:o}");
    }
}

#[test]
fn a_file_of_another_user_is_refused_and_left_as_it_is() {
    let (done, content, owner, mode) = save_over("other", 0o666, (7, 7));
    assert!(done.is_err_and(|e| e.is_denied()));
    assert_eq!((content.as_str(), owner, mode), ("old", (7, 7), 0o666));
}

#[test]
fn without_file_numbers_two_files_are_not_taken_for_one() {
    let d = neighbours("no-numbers");
    kernel::NO_NUMBERS.store(true, std::sync::atomic::Ordering::Relaxed);
    let over = fs::copy_file(&format!("{d}/a"), &format!("{d}/ta"));
    let itself = fs::copy_file(&format!("{d}/a"), &format!("{d}/./a"));
    kernel::NO_NUMBERS.store(false, std::sync::atomic::Ordering::Relaxed);
    assert_eq!(over, Ok(()));
    assert!(itself.is_err());
    let now = tree(&d);
    assert_eq!((now["a"].as_str(), now["ta"].as_str()), ("a", "a"));
}
