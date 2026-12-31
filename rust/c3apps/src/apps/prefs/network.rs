//! Network: what each interface of the kernel is doing (include/netinfo.h), re-read on every frame. Read only.
use meokit::net::{self, Kind};
use meokit::ui::{theme, Ui};
use alloc::format;
use alloc::string::String;
use alloc::vec::Vec;

pub fn page(ui: &mut Ui) {
    let list = net::interfaces();
    if list.is_empty() {
        ui.empty_state("No network interface");
        return;
    }
    for i in list.iter() {
        let kind = match i.kind {
            Kind::Ethernet => "Wired",
            Kind::Wifi => "Wi-Fi",
            Kind::Other => "Network",
        };
        let (state, color) = if !i.up {
            ("Off", theme::disabled_fg())
        } else if !i.link {
            (if i.kind == Kind::Wifi { "Not connected" } else { "Cable unplugged" }, theme::red())
        } else if !i.has_address() {
            ("Waiting for an address", theme::yellow())
        } else {
            ("Connected", theme::green())
        };
        let address = |a: [u8; 4]| if i.has_address() { net::ip_text(a) } else { String::from("none") };
        let dns = if i.dns.is_empty() { String::from("none") } else { i.dns.iter().map(|d| net::ip_text(*d)).collect::<Vec<_>>().join(", ") };
        ui.section(&format!("{} ({})", kind, i.name), Ui::group_height(6), |ui| {
            ui.status_row("Status", color, state);
            ui.value_row("IP address", &address(i.ip));
            ui.value_row("Subnet mask", &address(i.netmask));
            ui.value_row("Router", &address(i.gateway));
            ui.value_row("DNS servers", &dns);
            ui.value_row("Hardware address", &i.mac_text());
        });
    }
}
