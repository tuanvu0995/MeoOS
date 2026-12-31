//! The `hellogui` program (a process of its own): see src/apps/hello.rs
#![no_std]
#![no_main]
meokit::app!(c3apps::apps::hello::main);
