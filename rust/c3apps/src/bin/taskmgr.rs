//! The `taskmgr` program (a process of its own): see src/apps/taskmgr.rs
#![no_std]
#![no_main]
meokit::app!(c3apps::apps::taskmgr::main);
