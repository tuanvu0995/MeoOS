//! The picture in edit mode: what the pointer does on it with each tool, and what is drawn over it.

use super::*;
use meokit::gfx::Surface;

impl Editor {
    pub(super) fn canvas_area(&mut self, ui: &mut Ui, area: ui::Rect) {
        ui.canvas().fill(area.x, area.y, area.w, area.h, theme::desktop());
        let pointer = ui.pointer_area(area);
        // the view, the pointer in it and all that is drawn over the picture are in real pixels
        let percent = ui.canvas().percent();
        let real = realpx::area(area, percent);
        let inner = ui::Rect { x: area.x + MARGIN, y: area.y + MARGIN, w: (area.w - 2 * MARGIN).max(1), h: (area.h - 2 * MARGIN).max(1) };
        let inner = realpx::area(inner, percent);
        let screen = (inner.w.max(1) as u32, inner.h.max(1) as u32);
        let size = (self.size.0 as u32, self.size.1 as u32);
        let view = self.view.get_or_insert_with(|| View::new(size, screen));
        view.resize(screen);
        let (px, py) = (realpx::px(pointer.x, percent) - inner.x, realpx::px(pointer.y, percent) - inner.y);
        if pointer.scroll > 0 {
            view.zoom_in((px, py));
        } else if pointer.scroll < 0 {
            view.zoom_out((px, py));
        }
        let view = *view;
        let shown = view.to_screen(Rect::new(0, 0, size.0 as i32, size.1 as i32));
        match self.tool {
            CROP => self.crop_pointer(ui, &view, &pointer, shown, (px, py)),
            DRAW => self.draw_pointer(ui, &view, &pointer, (px, py)),
            _ => {
                // nothing to draw with: a drag moves a zoomed picture
                if pointer.pressed {
                    self.pan = Some((px, py));
                }
                if let (true, Some(from), Some(v)) = (pointer.held, self.pan, &mut self.view) {
                    v.pan(px - from.0, py - from.1);
                    self.pan = Some((px, py));
                }
            }
        }
        let view = self.view.unwrap_or(view);
        let margin = (inner.x - real.x, inner.y - real.y);
        self.draw_picture(ui, &view, area, margin);
    }

    fn crop_pointer(&mut self, ui: &mut Ui, view: &View, p: &ui::Pointer, shown: Rect, at: (i32, i32)) {
        if p.pressed {
            self.drag = Some(Drag::begin(Some(view.to_screen(self.selection)), at.0, at.1));
        }
        let Some(drag) = self.drag else { return };
        if p.held && !p.pressed {
            let mut r = view.rect_to_picture(drag.at(at.0, at.1, shown));
            let bounds = Rect::new(0, 0, self.size.0 as i32, self.size.1 as i32);
            if let Some(ratio) = SHAPES[self.shape].1.ratio((self.size.0 as u32, self.size.1 as u32)) {
                let keep = match drag {
                    Drag::Resize { handle, .. } => Some(handle),
                    _ => None,
                };
                r = crop::shaped(r, ratio, keep, bounds);
            }
            if r != self.selection {
                self.select(r);
                ui.request_frame(); // the fields are above the picture
            }
        }
        if p.released {
            self.drag = None;
        }
    }

    fn draw_pointer(&mut self, ui: &mut Ui, view: &View, p: &ui::Pointer, at: (i32, i32)) {
        let (x, y) = view.to_picture(at.0, at.1);
        let here = Point::new(x, y);
        if self.pen == TEXT {
            if p.pressed {
                self.commit();
                self.lettering = Some(Lettering { at: (x / SUB, y / SUB), text: String::new() });
                ui.request_frame();
            }
            return;
        }
        if p.pressed {
            self.stroke = alloc::vec![here];
        } else if p.held && !self.stroke.is_empty() {
            if self.pen == PEN {
                if self.stroke.len() < STROKE_MAX && self.stroke.last() != Some(&here) {
                    self.stroke.push(here);
                }
            } else {
                self.stroke.truncate(1);
                self.stroke.push(here);
            }
            ui.request_frame();
        }
        if p.released && !self.stroke.is_empty() {
            let points = core::mem::take(&mut self.stroke);
            if let Some(change) = self.change_of(points) {
                self.apply(change);
            }
            ui.request_frame();
        }
    }

    /// The change a finished stroke stands for.
    fn change_of(&self, points: Vec<Point>) -> Option<Change> {
        let (first, last) = (*points.first()?, *points.last()?);
        if self.pen == PEN {
            return Some(Change::Draw { shape: edit::Shape::Pen(points), width: self.width(), colour: self.colour() });
        }
        if first == last {
            return None; // a click is not a shape
        }
        if self.pen == BLUR {
            let area = Rect::new(
                first.x.min(last.x) / SUB,
                first.y.min(last.y) / SUB,
                (first.x - last.x).abs() / SUB,
                (first.y - last.y).abs() / SUB,
            );
            let size = (self.size.0.max(self.size.1) / 100 * [1, 2, 3][self.thickness]).max(4) as u32;
            return (!area.is_empty()).then_some(Change::Pixelate { area, size });
        }
        let shape = match PENS[self.pen] {
            "line" => edit::Shape::Line(first, last),
            "arrow" => edit::Shape::Arrow(first, last),
            "rect" => edit::Shape::Rectangle(first, last),
            _ => edit::Shape::Ellipse(first, last),
        };
        Some(Change::Draw { shape, width: self.width(), colour: self.colour() })
    }

    /// The visible part of the picture, with the stroke or text under way painted on it at screen size, and the
    /// crop frame over it.
    /// `margin`: from the corner of `area` to the view, in real pixels.
    fn draw_picture(&mut self, ui: &mut Ui, view: &View, area: ui::Rect, margin: (i32, i32)) {
        let placement = view.placement();
        let mut canvas = core::mem::take(&mut self.canvas);
        if let Some((pixels, version)) = canvas.pixels(self.ed.picture(), &placement, theme::desktop(), self.adjust, self.generation) {
            self.draw_over(ui, view, area, margin, pixels, version);
        }
        self.canvas = canvas;
    }

    fn draw_over(&self, ui: &mut Ui, view: &View, area: ui::Rect, margin: (i32, i32), pixels: &[u32], version: u32) {
        let percent = ui.canvas().percent();
        let placement = view.placement();
        let (window, scale) = (placement.window, i64::from(view.scale()));
        let at = (margin.0 + placement.at.0, margin.1 + placement.at.1);
        let lettering = self.lettering.as_ref();
        if self.stroke.len() < 2 && lettering.is_none() {
            // what the pixels do not know: where they are, and the crop frame over them
            let c = self.selection;
            let shown = [at.0, at.1, c.x, c.y, c.w, c.h, self.tool as i32, theme::accent() as i32].iter().fold(version, |h, v| h.wrapping_mul(31).wrapping_add(*v as u32));
            realpx::paint(ui.canvas(), area, theme::desktop(), shown, |s, (x, y)| {
                s.blit(x + at.0, y + at.1, window.w, window.h, pixels, version);
                if self.tool == CROP {
                    self.draw_crop(s, view, ui::Rect { x, y, ..realpx::area(area, percent) }, (x + margin.0, y + margin.1), percent);
                }
            });
            return;
        }
        // picture units to units of the visible window
        let map = |v: i32, from: i32| (i64::from(v) * scale / i64::from(ONE)) as i32 - from * SUB;
        let Some(image) = Image::from_vec(pixels.to_vec(), window.w as usize, window.h as usize) else { return };
        let mut preview = Picture::opaque(image);
        let width = (i64::from(self.width()) * scale / i64::from(ONE)).max(i64::from(SUB)) as i32;
        let points: Vec<Point> = self.stroke.iter().map(|p| Point::new(map(p.x, window.x), map(p.y, window.y))).collect();
        let mut hash = version;
        for p in &points {
            hash = hash.wrapping_mul(31).wrapping_add(p.x as u32).wrapping_mul(31).wrapping_add(p.y as u32);
        }
        let colour = self.colour();
        if let [first, .., last] = points[..] {
            let _ = match PENS[self.pen] {
                "pen" | "line" => draw::polyline(&mut preview, &points, width, colour),
                "arrow" => draw::arrow(&mut preview, first, last, width, colour),
                "rect" => draw::rectangle(&mut preview, first, last, width, colour),
                "oval" => draw::ellipse(&mut preview, first, last, width, colour),
                // the area that will be pixelated, outlined
                _ => draw::rectangle(&mut preview, first, last, SUB, WHITE),
            };
        }
        let mut caret = None;
        if let Some(t) = lettering {
            let at = view.to_screen(Rect::new(t.at.0, t.at.1, 0, 0));
            let (tx, ty) = (at.x - placement.at.0, at.y - placement.at.1);
            let height = (self.text_height() as i64 * scale / i64::from(ONE)).max(8) as usize;
            let mut end = tx;
            if let Some((w, cover)) = lettering::cover(&t.text, height) {
                let rect = Rect::new(tx, ty, w as i32, height as i32);
                if let Some(mask) = Mask::from_cover(rect, cover) {
                    mask.paint(&mut preview, colour);
                    end += w as i32;
                }
            }
            for b in t.text.bytes() {
                hash = hash.wrapping_mul(31).wrapping_add(u32::from(b));
            }
            hash = hash.wrapping_mul(31).wrapping_add(height as u32); // Thin, Medium, Thick
            hash = hash.wrapping_add((tx * 8191 + ty) as u32).wrapping_add(colour);
            caret = Some((end, ty, height as i32));
        }
        let hash = hash.wrapping_add(1 << 31);
        let shown = [at.0, at.1].iter().fold(hash, |h, v| h.wrapping_mul(31).wrapping_add(*v as u32));
        realpx::paint(ui.canvas(), area, theme::desktop(), shown, |s, (x, y)| {
            s.blit(x + at.0, y + at.1, window.w, window.h, preview.image.pixels(), hash);
            if let Some((cx, cy, h)) = caret {
                let real = realpx::area(area, percent);
                s.clip(x, y, real.w, real.h);
                s.fill(x + at.0 + cx, y + at.1 + cy, realpx::px(2, percent), h, theme::accent());
                s.clip_reset();
            }
        });
    }

    /// `area` and `origin` (the corner of the view) are real pixels of `surface`.
    fn draw_crop(&self, surface: &mut Surface, view: &View, area: ui::Rect, origin: (i32, i32), percent: i32) {
        let (line, handle) = (realpx::px(1, percent).max(1), realpx::px(HANDLE, percent));
        let at = |r: Rect| Rect::new(r.x + origin.0, r.y + origin.1, r.w, r.h);
        let all = at(view.to_screen(Rect::new(0, 0, self.size.0 as i32, self.size.1 as i32)));
        let s = at(view.to_screen(self.selection));
        surface.clip(area.x, area.y, area.w, area.h);
        surface.fill(all.x, all.y, all.w, s.y - all.y, SHADE);
        surface.fill(all.x, s.y + s.h, all.w, all.y + all.h - s.y - s.h, SHADE);
        surface.fill(all.x, s.y, s.x - all.x, s.h, SHADE);
        surface.fill(s.x + s.w, s.y, all.x + all.w - s.x - s.w, s.h, SHADE);
        for n in 1..3 {
            surface.fill(s.x + s.w * n / 3, s.y, line, s.h, THIRDS);
            surface.fill(s.x, s.y + s.h * n / 3, s.w, line, THIRDS);
        }
        surface.border(s.x, s.y, s.w, s.h, 0, line, 0xFF00_0000 | WHITE);
        for i in 0..3 {
            for j in 0..3 {
                if (i, j) != (1, 1) {
                    let (x, y) = (s.x + s.w * i / 2 - handle / 2, s.y + s.h * j / 2 - handle / 2);
                    surface.fill(x, y, handle, handle, theme::accent());
                    surface.border(x, y, handle, handle, 0, line, theme::icon_dark());
                }
            }
        }
        surface.clip_reset();
    }
}
