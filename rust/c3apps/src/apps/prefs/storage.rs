//! Storage: how full the system disk is.
use meokit::fs;
use meokit::sys;
use meokit::ui::{theme, Ui};
use meokit::ui_extra::ButtonKind;
use alloc::format;
use alloc::string::String;

const MIB: u64 = 1024 * 1024;
const GIB: u64 = 1024 * MIB;

/// "3.6 / 16 GiB", or in MiB for a disk under 1 GiB.
fn usage(used: u64, total: u64) -> String {
    if total < GIB {
        return format!("{} / {} MiB", used / MIB, total / MIB);
    }
    let tenths = |n: u64| (n * 10 + GIB / 2) / GIB;
    let number = |n: u64| if n % 10 == 0 { format!("{}", n / 10) } else { format!("{}.{}", n / 10, n % 10) };
    format!("{} / {} GiB", number(tenths(used)), number(tenths(total)))
}

pub fn page(ui: &mut Ui) {
    let (total, used) = fs::disk_usage().unwrap_or((0, 0));
    ui.section("Disks", Ui::group_height(1) - theme::ROW_H + theme::CTRL_H, |ui| {
        let percent = if total > 0 { (used * 100 / total) as i32 } else { 0 };
        ui.meter_row("System", percent, &usage(used, total), theme::pink());
    });
    if ui.footer_row("", &[("Open in Files", ButtonKind::Normal, true)]) == Some(0) {
        sys::launch("explorer /");
    }
}
