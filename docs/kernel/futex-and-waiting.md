# Waiting: semaphores, futex, ppoll, epoll, and how a wait ends

How a task sleeps inside the kernel, who wakes it, and what a kill or a signal does to a sleeper. It assumes
[system-call-path.md](system-call-path.md). The scheduler itself is in [kernel.md](../kernel.md#scheduler).

**Covers:** `kernel/sched.c` (semaphores, kill), `kernel/ksync.c`, `kernel/poll.c`, `proc/futex.c`,
`proc/poll.c`, `proc/epoll.c`, `proc/signal.c` (`wake`, `signal_pending`). Change this page together with those
files.

## The building blocks

```mermaid
flowchart TB
    subgraph calls["System calls"]
        futex["futex<br/>proc/futex.c"]
        ppoll["ppoll, eventfd<br/>proc/poll.c"]
        epoll["epoll_pwait<br/>proc/epoll.c"]
    end
    poll["poll_begin, poll_watch, poll_sleep, poll_end<br/>a slot per task, a set of watchers per bit<br/>kernel/poll.c"]
    rm["rmutex<br/>kernel/ksync.c"]
    sem["sem_wait_timeout, sem_post<br/>kernel/sched.c"]
    ev["Whoever changes an object<br/>(pipe, socket, window, pty)"]

    futex --> sem
    ppoll --> poll
    epoll --> poll
    poll --> sem
    rm --> sem
    ev -- "poll_notify(key)" --> poll
```

Every sleep in this picture ends in a semaphore. The task is `T_BLOCKED` until `sem_post` or the timeout.

### Semaphores and rmutex

`sem_t` is only a count. A waiter that finds it at zero is put on one of 64 lists chosen by the semaphore's
address. `sem_post` wakes one of them: the highest priority, and among equals the one that has not run for the
longest. It is safe in an interrupt handler. The idle task of core 0 never blocks: it waits for an interrupt and
looks again.

`rmutex` (`include/ksync.h`) is a semaphore with an owner and a depth, so the owner may lock it again.

- `rmutex_lock` first calls `task_nokill_enter`, so a kill waits until the unlock.
- A waiter wakes every 100 ms and takes the lock over if the owner is dead (`take_over`). That happens after an
  owner faulted while holding it.
- It must be initialized (`RMUTEX_INIT` or `rmutex_init`). An all-zero one never unlocks.
- `rmutex_lock_timeout` is the same wait with an end, in steps of 100 ms: false, and nothing is held. A forced
  shutdown uses it so that a display server that keeps its lock cannot hang it.
- `rmutex_trylock` does not wait at all: false, and nothing is held, if a live task holds it. It takes over the
  lock of a dead owner. A timer callback uses it, because all kernel timers run on one task.

## futex

`sys_futex` supports `WAIT`, `WAKE`, `WAIT_BITSET`, `WAKE_BITSET`, `REQUEUE` and `CMP_REQUEUE`. The key is the
address space and the address, or for a shared word [the word itself](#shared-memory). The waiter record is part of the sleeping thread (`struct uthread`), in one of 64
buckets; it holds its own semaphore.

```mermaid
sequenceDiagram
    participant W as Waiter
    participant F as proc/futex.c
    participant K as Waker

    W->>F: FUTEX_WAIT(address, value)
    F->>F: user_page_held, the page stays mapped
    F->>F: with the kernel lock: compare the word, enqueue
    F->>F: sem_wait(wake)
    K->>K: store the new value
    K->>F: FUTEX_WAKE(address)
    F->>F: with the kernel lock: dequeue, sem_post(wake)
    F-->>W: 0
```

No wake-up is lost: comparing and queueing happen in one section of the kernel lock. A waker either stored the
value before that section (the waiter gets `-EAGAIN`) or finds the waiter in the bucket.

### Shared memory

A word in a mapping of a shared object (today: a `memfd`), used without `FUTEX_PRIVATE_FLAG`, is keyed by the
kernel's address of the word: every process that maps the object gets the same key. The page is held while a
waiter or a call uses the key, so that the address cannot come to mean another word. A private mapping of an
object must not be keyed this way (its pages change on a write).

## Waiting for one of several objects

`ppoll`, `epoll_pwait` and `eventfd` use the same kernel mechanism (`include/poll.h`). A key is any address that
stands for an object. It is never dereferenced, only hashed to one of 64 bits.

```text
poll_begin();
for (;;) {
    for each object: poll_watch(key), then look at its state
    if ready or the time is up: break
    poll_sleep(ms)
}
poll_end();
```

- **Watch first, then look.** The notifier changes the state first, then calls `poll_notify(key)`. With a memory
  barrier on both sides, one of the two always sees the other.
- Two keys can share a bit, so a waiter may wake for nothing and sleeps again.
- `poll_notify` never sleeps or allocates, so a task or an interrupt handler may call it.
- What a descriptor is ready for is its `fdops.poll`. A file's answers that it is ready (a device file asks its
  driver). A descriptor without one (a memory file, a folder, an `epoll` instance) is always ready, so an `epoll`
  descriptor inside `ppoll` always reads as ready.
- `epoll` keeps the list of descriptors. For `EPOLLET` it compares the notification count of the watched bits
  (`poll_edges`) with the count at the last report. Keys that share a bit share its count, so an edge may be
  reported that did not happen, never the reverse.

### Who watches what

`kernel/poll.c` keeps both directions, from a task to its bits and from a bit to its tasks, in fixed arrays:

| Data | Size | Holds |
|---|---|---|
| `waiters` | one slot per task slot (`MAX_SLOTS`, 1024) | the task's `mask` of watched bits, its `serial`, the semaphore it sleeps on (`wake`) |
| `watchers` | 64 sets of one bit per task slot, 8 KB in all | by poll bit: the tasks whose `mask` has it |
| `nwatchers` | 64 counts | the size of each set |
| `armed` | 64 bits | the bits with a set that is not empty |
| `notified` | 64 counts | the notifications of each bit, ever |

```mermaid
flowchart TB
    subgraph waiter["The waiter"]
        w["poll_watch(key)<br/>enter the set of the key's bit,<br/>set the bit in mask and armed"]
        look["barrier, then look at the object"]
        sl["poll_sleep<br/>sem_wait on its slot"]
        en["poll_end<br/>leave every set in mask"]
        w --> look
        look -- "not ready" --> sl
        sl -- "look again" --> w
        look -- "ready or time up" --> en
    end
    subgraph notifier["Whoever changed the object"]
        n["poll_notify(key)<br/>barrier, raise notified of the bit,<br/>barrier"]
        a{"bit set in armed?"}
        none["return"]
        walk["for each task in the set of the bit"]
        alive{"same task,<br/>still alive?"}
        post["sem_post, unless a post<br/>is already kept"]
        drop["take the slot out<br/>of all its sets"]
        n --> a
        a -- no --> none
        a -- yes --> walk
        walk --> alive
        alive -- yes --> post
        alive -- no --> drop
    end
    post -. "ends the sleep" .-> sl
```

- **Cost.** A notification visits the set of its bit: 16 words, then one step for each task in it. `poll_watch`
  adds to one set, and `poll_begin` and `poll_end` touch only the sets in the task's own `mask`. Tasks that wait
  for other bits, or do not wait, are not visited.
- **No lost wake-up.** A waiter that entered a set before `armed` was read is found there. One that entered later
  reads the new state. A post that comes before the sleep stays in the semaphore. The full argument is at the top
  of `kernel/poll.c`.
- **Signals** do not go through the sets: `poll_wake` posts the semaphore of the task, and `poll_sleep` looks for a
  pending signal before it sleeps.
- There are no list nodes, so nothing can dangle. The sets and `armed` change only with interrupts masked, which
  holds the kernel lock.

The tables of events per kind of descriptor and the limits are in
[syscall-design.md](../syscall-design.md#waiting-for-several-things-ppoll-eventfd2-the-window-descriptor) and
[the epoll section](../syscall-design.md#keeping-a-list-to-wait-on-epoll).

## How a kill ends a wait

`task_kill` looks at one thing: the task's `nokill` count.

```mermaid
flowchart TB
    k["task_kill"] --> q{"nokill is 0?"}
    q -- yes --> z["state = T_ZOMBIE<br/>the sleeper never returns"]
    q -- no --> f["TF_KILLED is set<br/>nobody is woken"]
    f --> s["the wait returns by itself:<br/>a time slice of the wait, or the event"]
    s --> l["task_nokill_leave<br/>the task ends"]
    z --> r["reaper: futex_leave, close descriptors"]
    l --> r
```

A task that holds nothing ends where it sleeps: futex, `ppoll`, pipes and local sockets need no code for it, and
`sem_post` skips dead waiters. A task that is ended while it sleeps in `poll_sleep` never reaches `poll_end`, so its
entries stay in the sets. They are dropped by the next notification of one of its bits (`task_alive` and the
`serial` tell that the waiter is gone) or by the next `poll_begin` in the same slot, whichever comes first. The
shell command `pollslot` (`TESTS=1`, `proc/poll_test.c`) checks that the next user of such a slot is not woken by
what was left.

Inside a no-kill section a wait must be bounded and ask `task_kill_pending`, as network sockets do
([network.md](../network.md#ending-a-task-that-is-using-the-network)). The rule is in
[kernel.md](../kernel.md#a-task-is-never-torn-down-while-it-holds-a-kernel-lock).

## How a signal ends a wait

`send` (`proc/signal.c`) marks the signal pending, sets `sig.interrupt` and calls `wake`:

| Sleeper is in | Woken by | It then |
|---|---|---|
| `ppoll`, `epoll_pwait`, `eventfd`, local socket, `nanosleep`, `sigsuspend` | `poll_wake` | sees `signal_pending` |
| `futex` | a post on the waiter's semaphore (it stays queued) | sees `signal_pending` |
| `wait4` | a post on `child_ended` | sees `signal_pending` |
| pipe | nothing: it looks every 50 ms (`kernel/pipe.c`) | returns `-EINTR` or the part done |
| network socket | nothing: it looks every 500 ms (`net/netsock.c`) | returns `EINTR` |
| user mode on another core | `smp_kick` | takes the signal on the way back |

`rmutex_lock`, disk transfers, terminal and pseudo-terminal reads, `/dev/dsp` and window waits are not
interrupted. On the way out of the kernel
`signal_deliver` runs the handler. An `-EINTR` call is made again when no handler ran or it has `SA_RESTART`,
except the calls listed in `restartable`: `ppoll`, `epoll_pwait`, `nanosleep`, `clock_nanosleep`, `sigsuspend`,
`sigtimedwait` and `FUTEX_WAIT` with a timeout.
Delivery: [signals.md](signals.md) and [syscall-design.md](../syscall-design.md#signals).
