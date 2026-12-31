//! The `desktop` program (a process of its own, started with the session): see src/apps/desktop/mod.rs
#![no_std]
#![no_main]
meokit::app!(c3apps::apps::desktop::main);
