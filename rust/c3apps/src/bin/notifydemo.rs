//! The `notifydemo` program (a process of its own): see src/apps/notifydemo.rs
#![no_std]
#![no_main]
meokit::app!(c3apps::apps::notifydemo::main);

// Needed by an installed copy only (tools/sandbox-qemu-test.py makes one); the program of the image is a system app.
meokit::app_manifest!([meokit::sandbox::Permission::Notifications]);
