// Host tests of what Task Manager knows about tasks (rust/c3apps/src/taskmodel.rs); run by tools/test-input.sh.
extern crate alloc;
#[path = "../rust/c3apps/src/taskmodel.rs"]
mod taskmodel;

use alloc::string::String;
use taskmodel::{
    merge_procs, parse_tasks, percent_of, rate_scale, write_memory, write_rate, write_usage, Task, LINGER, RATE_SCALE_FLOOR,
};

const TASKS: &str = "PID PRI STATE STACK_USED STACK_SIZE RUNTIME_MS NAME ESSENTIAL\n\
0 0 3 100 8192 5000 idle 1\n\
1 1 5 900 8192 20 init 1\n\
7 1 4 900 8192 300 wdtd 0\n\
8 1 4 900 8192 40 sshd 0\n\
9 1 4 900 8192 70 files 0\n";

fn tasks(text: &str) -> ([Task; 8], usize) {
    let mut out = [Task::EMPTY; 8];
    let n = parse_tasks(text, &mut out);
    (out, n)
}

#[test]
fn reads_tasks_with_the_essential_column() {
    let (t, n) = tasks(TASKS);
    assert_eq!(n, 5);
    assert_eq!((t[1].pid, t[1].name(), t[1].runtime_ms, t[1].essential), (1, "init", 20, Some(true)));
    assert_eq!(t[2].essential, Some(false));
}

#[test]
fn a_kernel_without_the_column_leaves_essential_unknown() {
    let (t, n) = tasks("PID PRI STATE STACK_USED STACK_SIZE RUNTIME_MS NAME\n1 1 5 9 9 20 init\nbroken line\n");
    assert_eq!(n, 1);
    assert_eq!(t[0].essential, None);
    assert!(!t[0].protected(50)); // the kernel is the guard
}

#[test]
fn a_program_with_the_name_of_a_system_task_is_not_protected() {
    let (t, _) = tasks(TASKS);
    let wdtd = &t[2];
    assert_eq!(wdtd.name(), "wdtd");
    assert!(!wdtd.protected(50));
    assert!(t[1].protected(50)); // essential by the kernel's flag
    assert!(t[4].protected(9)); // Task Manager itself
}

#[test]
fn reads_procs_by_column_name() {
    let (mut t, n) = tasks(TASKS);
    merge_procs(
        "PID SERIAL UID THREADS RUNTIME_MS RSS_KB TABLES_KB SYSCALLS FAULTS WINDOWS SYSTEM ESSENTIAL LABEL APP_ID EXE\n\
         7 31 0 1 300 1200 8 1 1 0 0 0 - wdtd /home/a b/wdtd\n\
         8 32 0 1 40 900 8 1 1 - 0 1 web sshd /system/apps/sshd\n\
         9 33 0 1 70 8294 8 1 1 2 1 0 - files /system/apps/files\n\
         99 1 0 1 1 1 1 1 1 1 1 1 x y /z\n",
        &mut t[..n],
    );
    assert_eq!((t[2].serial, t[2].memory_kb, t[2].windows, t[2].service), (Some(31), Some(1200), Some(0), false));
    assert_eq!((t[3].windows, t[3].service, t[3].essential), (None, true, Some(true)));
    assert_eq!(t[4].windows, Some(2));
    assert_eq!(t[0].memory_kb, None); // a kernel task
}

#[test]
fn missing_columns_stay_unknown() {
    let (mut t, n) = tasks(TASKS);
    merge_procs("PID RSS_KB TABLES_KB SYSCALLS FAULTS SYSTEM APP_ID EXE\n9 2048 8 1 1 1 files /system/apps/files\n", &mut t[..n]);
    assert_eq!((t[4].memory_kb, t[4].windows, t[4].serial, t[4].service), (Some(2048), None, None, false));
    assert_eq!(t[4].essential, Some(false)); // as /proc/tasks said
    merge_procs("", &mut t[..n]); // no such file
}

#[test]
fn sleeping_tasks_hide_unless_they_may_have_a_window() {
    let asleep = |process, windows, service, essential| {
        let mut t = Task::EMPTY;
        (t.prio, t.quiet) = (1, LINGER);
        (t.process, t.windows, t.service, t.essential) = (process, windows, service, essential);
        t
    };
    assert!(!asleep(false, None, false, Some(false)).listed(false, false)); // a kernel task
    assert!(!asleep(false, None, false, None).listed(false, false));
    assert!(asleep(true, None, false, Some(false)).listed(false, false)); // a process may have a window
    assert!(!asleep(true, None, true, None).listed(false, false)); // a service
    assert!(!asleep(true, None, false, Some(true)).listed(false, false));
    assert!(!asleep(true, Some(0), false, None).listed(false, false));
    assert!(asleep(true, Some(1), true, Some(true)).listed(false, false)); // a window keeps it listed
    assert!(asleep(false, None, false, None).listed(true, false)); // show all
    assert!(asleep(false, None, false, None).listed(false, true)); // selected or asked about
    assert!(!Task::EMPTY.listed(true, true)); // priority 0, the idle task: never
}

#[test]
fn procs_tells_processes_from_kernel_tasks() {
    let (mut t, n) = tasks(TASKS);
    merge_procs("PID RSS_KB TABLES_KB SYSCALLS FAULTS SYSTEM APP_ID EXE\n9 2048 8 1 1 1 files /system/apps/files\n", &mut t[..n]);
    assert!(t[4].process && !t[3].process);
}

#[test]
fn a_reused_pid_is_another_task() {
    let (t, _) = tasks(TASKS);
    let mut a = t[4];
    let mut b = t[4];
    assert!(a.same_task(&b));
    (a.serial, b.serial) = (Some(1), Some(2));
    assert!(!a.same_task(&b));
    assert!(!t[4].same_task(&t[3]));
}

#[test]
fn figures() {
    let memory = |kb| {
        let mut s = String::new();
        write_memory(&mut s, kb).unwrap();
        s
    };
    assert_eq!(memory(Some(43008)), "42.0M");
    assert_eq!(memory(Some(1_572_864)), "1.5G");
    assert_eq!(memory(None), "-");
    let usage = |used, total| {
        let mut s = String::new();
        write_usage(&mut s, used, total).unwrap();
        s
    };
    assert_eq!(usage(650_117, 2_097_152), "0.62/2.0G");
    assert_eq!(usage(63_488, 131_072), "62/128M");
    let rate = |b| {
        let mut s = String::new();
        write_rate(&mut s, b).unwrap();
        s
    };
    assert_eq!((rate(512), rate(43_008), rate(1_572_864)), ("512".into(), "42K".into(), "1.5M".into()));
}

#[test]
fn network_graphs_scale_to_the_highest_rate_shown() {
    assert_eq!(rate_scale([].into_iter()), RATE_SCALE_FLOOR);
    assert_eq!(rate_scale([10, 2_000].into_iter()), 100 * 1024); // the floor
    assert_eq!(rate_scale([300_000, 5_000_000, 10].into_iter()), 5_000_000);
    assert_eq!((percent_of(0, 102_400), percent_of(51_200, 102_400), percent_of(u32::MAX, u32::MAX)), (0, 50, 100));
    assert_eq!(percent_of(200, 100), 100);
}

#[test]
fn memory_is_the_private_part_where_the_kernel_reports_it() {
    let (mut t, n) = tasks(TASKS);
    merge_procs("PID RSS_KB PRIVATE_KB TABLES_KB EXE\n9 1800 1600 28 /system/apps/files\n8 900 - 8 /a\n", &mut t[..n]);
    assert_eq!(t[4].memory_kb, Some(1600));
    assert_eq!(t[3].memory_kb, None); // the column is there and says nothing
    merge_procs("PID RSS_KB TABLES_KB EXE\n9 1800 28 /system/apps/files\n", &mut t[..n]);
    assert_eq!(t[4].memory_kb, Some(1800));
}
