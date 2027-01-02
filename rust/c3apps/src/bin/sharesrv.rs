//! `sharesrv`: serves the shared folders over HTTP and WebDAV to the local network (docs/network/sharing.md). A service:
//! init runs it while sharing is on. It opens its port, confines itself to the shared folders and only then
//! reads what the network sends.
#![no_std]
#![no_main]
extern crate alloc;

#[path = "../share/mod.rs"]
mod share;

use alloc::string::String;
use alloc::vec::Vec;

fn run(_args: Vec<String>) {
    share::serve();
}

meokit::app!(run);
