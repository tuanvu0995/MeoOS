//! The PDF render helper: reads one document from its standard input and draws the rectangles of pages it is
//! asked for to its standard output (the protocol is rust/meokit/src/pdfproto.rs).
//!
//! A PDF file is data that must not be trusted, so this runs as a program of its own without any permission
//! (`Command::no_permissions`): it can compute and use its two pipes, nothing else. A fault or a panic in it
//! ends only itself, and the app sees the end of its output.
//!
//! It is the one program built with Rust's `std` (for musl, static-PIE): the renderer, hayro, needs it.

#[allow(dead_code)]
#[path = "../../../sdk/rust/meokit/src/pdfproto.rs"]
mod proto;

use hayro::hayro_interpret::{InterpreterSettings, TransformExt};
use hayro::hayro_syntax::page::Page;
use hayro::hayro_syntax::{LoadPdfError, Pdf};
use hayro::kurbo::Affine;
use hayro::vello_cpu::color::palette::css::WHITE;
use hayro::vello_cpu::{Pixmap, RasterizerSettings, RenderContext, Resources, TargetInit};
use hayro::{render_into, RenderCache, RenderSettings};
use std::io::{self, Read, Write};

fn main() {
    // an error here means the app is gone: there is nobody to tell
    let _ = run(&mut io::stdin().lock(), &mut io::stdout().lock());
}

/// One message: its kind and its bytes. `None` at the end of the input.
fn receive(input: &mut impl Read) -> io::Result<Option<(u8, Vec<u8>)>> {
    let mut head = [0u8; proto::HEADER];
    if input.read_exact(&mut head).is_err() {
        return Ok(None);
    }
    let len = proto::number(&head, 1).unwrap_or(0) as usize;
    if len > proto::MAX_FILE + 0x1_0000 {
        return Ok(Some((0, Vec::new())));
    }
    let mut body = vec![0; len];
    input.read_exact(&mut body)?;
    Ok(Some((head[0], body)))
}

fn send(out: &mut impl Write, kind: u8, parts: &[&[u8]]) -> io::Result<()> {
    out.write_all(&proto::header(kind, parts.iter().map(|p| p.len()).sum()))?;
    for part in parts {
        out.write_all(part)?;
    }
    out.flush()
}

fn open(body: &[u8]) -> Result<Pdf, u8> {
    let len = body.get(..2).map(|b| u16::from_le_bytes([b[0], b[1]]) as usize).ok_or(proto::FAIL_DAMAGED)?;
    let password = body.get(2..2 + len).and_then(|p| core::str::from_utf8(p).ok()).ok_or(proto::FAIL_DAMAGED)?;
    let file = &body[2 + len..];
    let pdf = Pdf::new_with_password(file.to_vec(), password).map_err(|e| match e {
        LoadPdfError::Decryption(_) => proto::FAIL_PASSWORD,
        LoadPdfError::Invalid => proto::FAIL_DAMAGED,
    })?;
    match pdf.pages().len() {
        0 => Err(proto::FAIL_DAMAGED),
        n if n > proto::MAX_PAGES => Err(proto::FAIL_TOO_BIG),
        _ => Ok(pdf),
    }
}

/// Draw `tile` of `page` on white and return its pixels as the display server wants them.
fn draw<'a>(page: &'a Page<'a>, cache: &RenderCache<'a>, settings: &InterpreterSettings, tile: proto::Tile) -> Vec<u8> {
    let mut ctx = RenderContext::new(tile.w as u16, tile.h as u16);
    let scale = tile.scale as f64 / 1000.0;
    let transform = Affine::translate((-(tile.x as f64), -(tile.y as f64)))
        * Affine::scale(scale)
        * page.initial_transform(true).to_kurbo();
    render_into(page, cache, settings, &RenderSettings::default(), &mut ctx, transform);
    ctx.flush();
    let mut pixmap = Pixmap::new(ctx.width(), ctx.height());
    let target = RasterizerSettings { target_init: TargetInit::Clear(WHITE), ..Default::default() };
    ctx.render_with(&mut pixmap, &mut Resources::default(), target);
    // RGBA (opaque, the background is white) to 0x00RRGGBB in memory order
    pixmap.data_as_u8_slice().chunks_exact(4).flat_map(|p| [p[2], p[1], p[0], 0]).collect()
}

fn run(input: &mut impl Read, out: &mut impl Write) -> io::Result<()> {
    let Some((proto::OPEN, body)) = receive(input)? else {
        return Ok(());
    };
    let pdf = match open(&body) {
        Ok(pdf) => pdf,
        Err(reason) => return send(out, proto::FAILED, &[&[reason]]),
    };
    drop(body);
    let pages = pdf.pages();
    let mut sizes = (pages.len() as u32).to_le_bytes().to_vec();
    for page in pages.iter() {
        let (w, h) = page.render_dimensions();
        sizes.extend_from_slice(&((w * 100.0) as u32).to_le_bytes());
        sizes.extend_from_slice(&((h * 100.0) as u32).to_le_bytes());
    }
    send(out, proto::OPENED, &[&sizes])?;

    let settings = InterpreterSettings::default();
    let cache = RenderCache::new();
    while let Some((kind, body)) = receive(input)? {
        let asked = proto::Tile::decode(&body).filter(|_| kind == proto::RENDER);
        let Some((tile, page)) = asked.and_then(|t| Some((t, pages.get(t.page as usize)?))) else {
            break; // not a request this program knows
        };
        let pixels = draw(page, &cache, &settings, tile);
        send(out, proto::PIXELS, &[&tile.encode(), &pixels])?;
    }
    Ok(())
}
