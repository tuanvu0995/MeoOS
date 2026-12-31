//! How Disks names things: sizes, disks and volumes, in the words of the design.

use alloc::format;
use alloc::string::String;
use alloc::vec::Vec;
use meokit::disks::{Bus, Disk, Lock, Part};
use meokit::gfx::Color;
use meokit::ui::theme;

/// "96M", "1.5G": one decimal only under 10, cut off, not rounded.
pub fn size(bytes: u64) -> String {
    const UNITS: [(u64, char); 4] = [(1 << 40, 'T'), (1 << 30, 'G'), (1 << 20, 'M'), (1 << 10, 'K')];
    for (unit, letter) in UNITS {
        if bytes >= unit {
            let (whole, tenth) = (bytes / unit, (bytes % unit) * 10 / unit);
            return if whole < 10 && tenth > 0 { format!("{}.{}{}", whole, tenth, letter) } else { format!("{}{}", whole, letter) };
        }
    }
    format!("{}B", bytes)
}

pub fn bus(disk: &Disk) -> &'static str {
    match disk.bus {
        Bus::Virtio => "Virtio",
        Bus::Usb => "USB",
        Bus::Nvme => "NVMe",
        Bus::Sata => "SATA",
    }
}

fn kind_of_disk(disk: &Disk) -> &'static str {
    match (disk.system, disk.external, disk.bus) {
        (true, _, _) => "System disk",
        (false, true, _) => "USB stick",
        (false, false, Bus::Nvme) => "NVMe disk",
        (false, false, Bus::Sata) => "SATA disk",
        (false, false, _) => "Virtio disk",
    }
}

/// The names in the column of disks: the kind alone, numbered from the second of a kind.
pub fn short_names(disks: &[Disk]) -> Vec<String> {
    (0..disks.len())
        .map(|i| {
            let kind = kind_of_disk(&disks[i]);
            let nth = 1 + disks[..i].iter().filter(|d| kind_of_disk(d) == kind).count();
            if nth == 1 { String::from(kind) } else { format!("{} {}", kind, nth) }
        })
        .collect()
}

/// The name in the heading of the page: the full model, which tells two disks of a kind apart.
pub fn heading(disk: &Disk, short: &str) -> String {
    if disk.system || disk.model.is_empty() {
        return String::from(short);
    }
    // USB sticks pad their vendor and product names with spaces
    disk.model.split_whitespace().collect::<Vec<_>>().join(" ")
}

/// The column tile: its colour and its 10 px glyph.
pub fn tile(disk: &Disk) -> (Color, &'static str) {
    match (disk.system, disk.external) {
        (true, _) => (theme::teal(), "gear"),
        (false, true) => (theme::green(), "key"),
        (false, false) => (theme::blue(), "box"),
    }
}

/// What a row of the volume table stands for.
#[derive(Clone, Copy, PartialEq, Eq)]
pub enum Content {
    /// EFI, recovery and reserved partitions.
    Boot(&'static str),
    Windows,
    OtherSystem,
    /// A MeoOS volume: the running system's, or any other SenFS.
    SenFs,
    Slot,
    Data,
    Free,
}

/// The root of the running system when it has no partition table.
fn is_root(disk: &Disk, part: &Part) -> bool {
    disk.system && part.number == 0
}

pub fn content(disk: &Disk, part: &Part) -> Content {
    match part.kind() {
        "EFI system" => Content::Boot("EFI"),
        "Microsoft reserved" => Content::Boot("Reserved"),
        "Windows recovery" => Content::Boot("Recovery"),
        "System" => Content::Slot,
        _ if is_root(disk, part) || part.fs == "SenFS" => Content::SenFs,
        _ if part.windows => Content::Windows,
        "Linux" | "Linux swap" => Content::OtherSystem,
        _ => Content::Data,
    }
}

pub fn color(disk: &Disk, content: Content) -> Color {
    match content {
        Content::Boot(_) | Content::Slot => theme::text2(),
        Content::Windows | Content::OtherSystem => theme::blue(),
        Content::SenFs if disk.system => theme::teal(),
        Content::SenFs => theme::green(),
        Content::Data => theme::yellow(),
        Content::Free => theme::bar_bg(),
    }
}

/// The volume's label, or its kind.
pub fn volume(disk: &Disk, part: &Part) -> String {
    // Windows names its own volume "Basic data partition": what was found in it says more
    if !part.name.is_empty() && content(disk, part) != Content::Windows {
        return part.name.clone();
    }
    String::from(match content(disk, part) {
        Content::Boot(word) => word,
        Content::Windows => "Windows",
        Content::SenFs if disk.system => "MeoOS",
        Content::Slot => "System",
        Content::Free => "Free space",
        _ => "Data",
    })
}

pub fn format_of(disk: &Disk, part: &Part) -> &'static str {
    match (content(disk, part), part.fs) {
        (Content::Slot, _) => "System",
        (Content::SenFs, _) => "SenFS",
        (_, "FAT") => "FAT32",
        (_, "") => "--",
        (_, fs) => fs,
    }
}

pub fn state(disk: &Disk, part: &Part) -> &'static str {
    if part.mounted.is_some() || is_root(disk, part) {
        return "Mounted";
    }
    match content(disk, part) {
        Content::Boot(_) | Content::Slot => "--",
        Content::SenFs => "Not mounted",
        _ if disk.lock != Lock::None => "Locked",
        _ => "Not mounted",
    }
}
