//! The `counter` program (a process of its own): see src/apps/counter.rs
#![no_std]
#![no_main]
meokit::app!(c3apps::apps::counter::main);
