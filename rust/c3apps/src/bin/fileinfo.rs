//! The `fileinfo` program (a process of its own): see src/apps/info.rs
#![no_std]
#![no_main]
meokit::app!(c3apps::apps::info::main);
