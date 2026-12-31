//! A counter: buttons, a big number and a checkbox.
use meokit::ui;
use alloc::string::String;
use alloc::vec::Vec;

pub fn main(_args: Vec<String>) {
    let mut n: i32 = 0;
    let mut step_by_ten = false;
    ui::run("Counter", 300, 230, |ui| {
        let step = if step_by_ten { 10 } else { 1 };
        ui.title(&alloc::format!("{}", n));
        ui.row(|ui| {
            if ui.button("−") {
                n -= step;
            }
            if ui.primary_button("+") {
                n += step;
            }
            if ui.button("Reset") {
                n = 0;
            }
        });
        ui.checkbox("Count by ten", &mut step_by_ten);
        ui.progress((n.rem_euclid(101)) as i32);
    });
}
