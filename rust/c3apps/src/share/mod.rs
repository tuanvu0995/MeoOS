//! The sharing server: one thread, one `poll`, at most [`CLIENTS`] connections (docs/network/sharing.md).

mod conn;
mod digest;
mod files;
mod http;
mod methods;
mod pages;

use alloc::string::String;
use alloc::vec::Vec;

use meokit::poll::{Poll, IN, OUT};
use meokit::share::{self as system, Listener, Share};
use meokit::sys;

use conn::{Conn, CHUNK};

/// Connections served at once; more wait in the listener's queue.
const CLIENTS: usize = 4;
/// The port of an address without one, and the one taken when another program has it (the web server).
const PORTS: [u16; 2] = [80, 8080];
/// How long the first port is waited for, in steps of `PORT_RETRY_MS`. A restarted server finds its own port
/// still taken for a moment: the kernel closes the sockets of the one before it after that one has ended.
const PORT_RETRIES: u32 = 20;
const PORT_RETRY_MS: u32 = 50;
/// An address that uses a share is reported again after this long.
const VISIT_MS: u64 = 60_000;
/// The exit status that tells init not to start the service again.
const NOT_AGAIN: i32 = 78;

pub struct Server {
    pub user: String,
    /// Each share and the hash of its password.
    pub shares: Vec<(Share, String)>,
    pub guard: digest::Guard,
    /// Numbers the temporary files of uploads.
    pub uploads: u32,
    seen: Vec<([u8; 4], usize, u64)>,
}

impl Server {
    pub fn visit(&mut self, addr: [u8; 4], share: usize, now: u64) {
        self.seen.retain(|&(_, _, at)| now - at < VISIT_MS);
        if self.seen.iter().any(|&(a, s, _)| a == addr && s == share) || self.seen.len() >= 64 {
            return;
        }
        self.seen.push((addr, share, now));
        system::visit(addr, share);
    }
}

/// Is `addr` on the subnet of one of the machine's interfaces? The firewall says so too; this holds with the
/// firewall off.
fn local(addr: [u8; 4]) -> bool {
    meokit::net::interfaces().iter().any(|i| {
        i.has_address() && i.netmask != [0; 4] && (0..4).all(|k| (addr[k] ^ i.ip[k]) & i.netmask[k] == 0)
    })
}

/// Milliseconds that do not wrap.
struct Clock {
    last: u32,
    total: u64,
}

impl Clock {
    fn now(&mut self) -> u64 {
        let t = sys::now_ms();
        self.total += u64::from(t.wrapping_sub(self.last));
        self.last = t;
        self.total
    }
}

/// The listener, on the first port if it comes free in time.
fn listen() -> Option<(Listener, u16)> {
    let [first, other] = PORTS;
    for _ in 0..PORT_RETRIES {
        if let Some(l) = Listener::open(first) {
            return Some((l, first));
        }
        sys::sleep_ms(PORT_RETRY_MS);
    }
    Listener::open(other).map(|l| (l, other))
}

pub fn serve() {
    let Some(config) = system::config() else { sys::exit(NOT_AGAIN) };
    if config.shares.is_empty() {
        sys::exit(NOT_AGAIN);
    }
    let Some((listener, port)) = listen() else { sys::exit(1) };
    // from here on nothing but the shared folders: before the first byte from the network is read
    if !system::confine(&config) || !system::ready(port) {
        sys::exit(1);
    }
    let mut server = Server {
        user: config.user,
        shares: config.shares,
        guard: digest::Guard::default(),
        uploads: 0,
        seen: Vec::new(),
    };
    run(&mut server, &listener);
}

fn run(server: &mut Server, listener: &Listener) -> ! {
    let mut conns: Vec<Conn> = Vec::new();
    let mut buf = alloc::vec![0u8; CHUNK];
    let mut clock = Clock { last: sys::now_ms(), total: 0 };
    loop {
        let room = conns.len() < CLIENTS || conns.iter().any(Conn::idle);
        let ready: Vec<bool>;
        let accept;
        {
            let mut poll = Poll::new();
            let listening = room.then(|| poll.add(listener, IN));
            let at: Vec<usize> = conns.iter().map(|c| poll.add(&c.sock, if c.wants_write() { OUT } else { IN })).collect();
            // only the time limits of connections need a wake-up of their own
            if poll.wait((!conns.is_empty()).then_some(1000)).is_err() {
                sys::sleep_ms(100);
            }
            ready = at.iter().map(|&i| poll.ready(i) != 0).collect();
            accept = listening.is_some_and(|i| poll.ready(i) != 0);
        }
        let now = clock.now();
        let mut ready = ready.into_iter();
        conns.retain_mut(|c| {
            let is_ready = ready.next().unwrap_or(false);
            (!is_ready || c.step(server, &mut buf, now)) && !c.expired(now)
        });
        if accept {
            if let Some((sock, addr)) = listener.accept() {
                if local(addr) {
                    if conns.len() >= CLIENTS {
                        // the connection that has waited longest between two requests makes room
                        if let Some(i) = (0..conns.len()).filter(|&i| conns[i].idle()).min_by_key(|&i| conns[i].last) {
                            conns.remove(i);
                        }
                    }
                    if conns.len() < CLIENTS {
                        conns.push(Conn::new(sock, addr, now));
                    }
                }
            }
        }
    }
}
