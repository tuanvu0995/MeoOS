//! The `permd` program (a process of its own): see src/apps/permd.rs
#![no_std]
#![no_main]
meokit::app!(c3apps::apps::permd::main);
