//! The second toolbar: the settings of the chosen tool.

use super::*;

impl Editor {
    pub(super) fn crop_bar(&mut self, ui: &mut Ui) {
        let names: Vec<&str> = SHAPES.iter().map(|s| s.0).collect();
        let (mut shaped, mut typed, mut reset, mut done) = (false, None, false, false);
        ui.muted("Shape");
        shaped |= ui.dropdown_w(&names, &mut self.shape, 104);
        separator(ui);
        for (i, field) in self.fields.iter_mut().enumerate() {
            if i == 1 {
                ui.muted("x");
            }
            let (changed, enter) = ui.text_input_w(field, NUMBER);
            if changed {
                typed = Some(i);
            }
            done |= enter;
        }
        ui.push_right(ui::text_button_width("Reset") + theme::ROW_GAP + ui::text_button_width("Apply"));
        reset |= ui.tool_button("Reset");
        done |= ui.tool_button("Apply");

        let bounds = Rect::new(0, 0, self.size.0 as i32, self.size.1 as i32);
        let ratio = SHAPES[self.shape].1.ratio((self.size.0 as u32, self.size.1 as u32));
        if shaped {
            if let Some(ratio) = ratio {
                let r = crop::shaped(bounds, ratio, None, bounds);
                self.select(r);
                ui.request_frame();
            }
        }
        if let Some(i) = typed {
            // the typed side leads; the text stays as typed
            if let Ok(v) = self.fields[i].trim().parse::<i32>() {
                let mut r = self.selection;
                if i == 0 {
                    r.w = v.clamp(1, bounds.w);
                } else {
                    r.h = v.clamp(1, bounds.h);
                }
                if let Some(ratio) = ratio {
                    r = crop::shaped(r, ratio, Some(if i == 0 { Handle::E } else { Handle::S }), bounds);
                    self.fields[1 - i] = if i == 0 { r.h } else { r.w }.to_string();
                }
                r.x = r.x.min(bounds.w - r.w).max(0);
                r.y = r.y.min(bounds.h - r.h).max(0);
                self.selection = r;
            }
        }
        if reset {
            self.shape = 0;
            self.select(bounds);
            ui.request_frame();
        }
        if done {
            self.apply_crop();
            ui.request_frame();
        }
    }

    pub(super) fn resize_bar(&mut self, ui: &mut Ui) {
        let mut done = false;
        ui.muted("Width");
        let (changed, enter) = ui.text_input_w(&mut self.sizes[0], NUMBER);
        done |= enter;
        if changed {
            self.typed_size(0);
        }
        if ui.glyph_button("link", true, self.keep) {
            self.keep = !self.keep;
            self.typed_size(0);
            ui.request_frame();
        }
        ui.muted("Height");
        let (changed, enter) = ui.text_input_w(&mut self.sizes[1], NUMBER);
        done |= enter;
        if changed {
            self.typed_size(1);
        }
        separator(ui);
        if ui.segmented(&["Pixels", "Percent"], &mut self.percent) {
            self.refresh();
            ui.request_frame();
        }
        ui.push_right(ui::text_button_width("Apply"));
        done |= ui.button_enabled("Apply", self.resize_target().is_some());
        if done {
            if let Some((w, h)) = self.resize_target() {
                if (w as usize, h as usize) != self.size {
                    self.apply(Change::Resize(w, h));
                    ui.request_frame();
                }
            }
        }
    }

    pub(super) fn draw_bar(&mut self, ui: &mut Ui) {
        for (i, name) in PENS.iter().enumerate() {
            if ui.glyph_button(name, true, self.pen == i) && self.pen != i {
                self.commit();
                self.pen = i;
                ui.request_frame();
            }
        }
        separator(ui);
        let inks = [theme::red(), theme::yellow(), theme::green(), theme::blue(), 0xFF00_0000 | WHITE, 0xFF00_0000 | BLACK];
        ui.paint_swatches(&inks, &mut self.ink);
        separator(ui);
        ui.segmented(&["Thin", "Medium", "Thick"], &mut self.thickness);
    }

    pub(super) fn adjust_bar(&mut self, ui: &mut Ui) {
        let values = [
            ("Brightness", &mut self.adjust.brightness),
            ("Contrast", &mut self.adjust.contrast),
            ("Colour", &mut self.adjust.colour),
        ];
        // a window as narrow as a small screen has less room between the sliders, so that Reset stays in it
        let apart = if ui.w < 840 { theme::SP3 } else { theme::SP6 + theme::SP2 };
        for (name, value) in values {
            ui.muted(name);
            ui.spacer(theme::SP1);
            let text = if *value > 0 { format!("+{}", value) } else { value.to_string() };
            if ui.range_slider(value, -100, 100, 128, &text, 28) {
                ui.request_frame(); // the figure was written before the slider moved
            }
            ui.spacer(apart);
        }
        ui.push_right(ui::text_button_width("Reset"));
        if ui.tool_button("Reset") {
            self.adjust = Adjust::default();
            ui.request_frame();
        }
    }
}

pub(super) fn separator(ui: &mut Ui) {
    ui.spacer(theme::SP2);
    ui.tool_sep();
    ui.spacer(theme::SP2);
}
