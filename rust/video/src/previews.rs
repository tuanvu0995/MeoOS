//! `video --previews`: no window. Answers requests for previews of videos on its standard input and output, for Files.
//! It is this program, and not one of its own, because the decoders are most of either.

use thumbs::server::serve_media;
use thumbs_helper::{unzip, Stdio};

pub fn serve() {
    serve_media(&mut Stdio::open(), |file, max_side| video_thumbs::handle(file, max_side, unzip));
}
