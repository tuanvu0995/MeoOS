//! The `sandboxdemo` program (a process of its own): see src/apps/sandboxdemo.rs
#![no_std]
#![no_main]
meokit::app!(c3apps::apps::sandboxdemo::main);

use meokit::sandbox::Permission;
// Desktop is left out on purpose: the demo shows that it is refused without a prompt.
meokit::app_manifest!([Permission::Documents, Permission::Downloads, Permission::FullDisk, Permission::Clipboard, Permission::Launch, Permission::Settings, Permission::Notifications, Permission::Network, Permission::NetListen, Permission::Gpu]);
