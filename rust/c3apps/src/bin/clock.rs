//! The `clock` program (a process of its own): see src/apps/clock/
#![no_std]
#![no_main]
meokit::app!(c3apps::apps::clock::main);
