//! The `explorer` program (a process of its own): see src/apps/explorer.rs
#![no_std]
#![no_main]
meokit::app!(c3apps::apps::explorer::main);
// several windows of it make sense: there are no tabs, and each window is its own instance
meokit::app_manifest!([], multiple_instances);
