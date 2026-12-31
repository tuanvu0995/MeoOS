//! The `editor` program (a process of its own): see src/apps/text_editor.rs
#![no_std]
#![no_main]
meokit::app!(c3apps::apps::text_editor::main);
// one window for all files, each in a tab: another launch hands its files to that window
meokit::app_manifest!([]);
