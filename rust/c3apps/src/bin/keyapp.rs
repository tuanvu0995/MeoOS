//! The `keyapp` program (a process of its own): see src/apps/keyapp.rs
#![no_std]
#![no_main]
meokit::app!(c3apps::apps::keyapp::main);
