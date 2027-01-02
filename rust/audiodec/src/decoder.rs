//! Packets to samples.
use alloc::boxed::Box;
use alloc::vec::Vec;

use symphonia_bundle_flac::FlacDecoder;
use symphonia_bundle_mp3::MpaDecoder;
use symphonia_codec_pcm::PcmDecoder;
use symphonia_codec_vorbis::VorbisDecoder;
use symphonia_core::audio::{Channels, Position};
use symphonia_core::codecs::audio::well_known::{
    CODEC_ID_AAC, CODEC_ID_FLAC, CODEC_ID_MP3, CODEC_ID_OPUS, CODEC_ID_VORBIS,
};
use symphonia_core::codecs::audio::{AudioCodecId, AudioCodecParameters, AudioDecoder, AudioDecoderOptions};
use symphonia_core::packet::PacketRef;
use symphonia_core::units::{Duration, Timestamp};

use crate::downmix::Downmix;
use crate::opus::Opus;
use crate::opus_head::{OpusHead, OPUS_RATE};
use crate::{Codec, Error, OUT_CHANNELS};

enum Engine {
    Symphonia(Box<dyn AudioDecoder>),
    Opus(Opus),
}

pub(crate) fn codec_of(id: AudioCodecId) -> Codec {
    match id {
        CODEC_ID_MP3 => Codec::Mp3,
        CODEC_ID_AAC => Codec::Aac,
        CODEC_ID_FLAC => Codec::Flac,
        CODEC_ID_VORBIS => Codec::Vorbis,
        CODEC_ID_OPUS => Codec::Opus,
        _ => Codec::Pcm,
    }
}

/// Decodes the packets of one stream to interleaved 16-bit stereo.
pub struct Decoder {
    engine: Engine,
    codec: Codec,
    rate: u32,
    channels: u32,
    delay: u32,
    /// Samples of the last packet with the channels of the stream.
    native: Vec<i16>,
}

impl Decoder {
    /// `config` is the codec's setup data as the container stores it:
    ///
    /// | Codec | MP4 | Matroska | Without a container |
    /// |---|---|---|---|
    /// | MP3 | empty | empty | empty |
    /// | FLAC | STREAMINFO block (34 bytes) | `fLaC` and the metadata blocks | either |
    /// | Vorbis | | the three headers with Xiph lacing | the same |
    /// | Opus | `OpusHead` (convert the `dOps` box) | `OpusHead` | `OpusHead` |
    ///
    /// `rate` and `channels` are what the container says; the codec's own data wins where it has them.
    pub fn open(codec: Codec, config: &[u8], rate: u32, channels: u32) -> Result<Decoder, Error> {
        let mut params = AudioCodecParameters::new();
        params.with_sample_rate(rate);
        if let Some(position) = Position::from_count(channels) {
            params.with_channels(Channels::Positioned(position));
        }
        match codec {
            Codec::Mp3 => params.for_codec(CODEC_ID_MP3),
            Codec::Flac => params
                .for_codec(CODEC_ID_FLAC)
                .with_extra_data(stream_info(config)?.into()),
            Codec::Vorbis => params.for_codec(CODEC_ID_VORBIS).with_extra_data(config.into()),
            Codec::Opus => params.for_codec(CODEC_ID_OPUS).with_extra_data(config.into()),
            // there is no AAC decoder (docs/apps/audio-decoding.md, "Patents")
            Codec::Aac | Codec::Pcm => return Err(Error::Unsupported),
        };
        Decoder::from_params(&params)
    }

    /// As [`Decoder::open`], with the parameters Symphonia's own file readers give.
    pub(crate) fn from_params(params: &AudioCodecParameters) -> Result<Decoder, Error> {
        let options = AudioDecoderOptions::default();
        let extra = params.extra_data.as_deref().unwrap_or(&[]);
        let mut delay = 0;
        let (codec, engine) = match params.codec {
            CODEC_ID_MP3 => (
                Codec::Mp3,
                Engine::Symphonia(Box::new(MpaDecoder::try_new(params, &options)?)),
            ),
            CODEC_ID_FLAC => (
                Codec::Flac,
                Engine::Symphonia(Box::new(FlacDecoder::try_new(params, &options)?)),
            ),
            CODEC_ID_VORBIS => (
                Codec::Vorbis,
                Engine::Symphonia(Box::new(VorbisDecoder::try_new(params, &options)?)),
            ),
            CODEC_ID_AAC => return Err(Error::Unsupported),
            CODEC_ID_OPUS => {
                let head = OpusHead::parse(extra)?;
                delay = head.pre_skip;
                (Codec::Opus, Engine::Opus(Opus::new(&head)?))
            }
            _ => (
                Codec::Pcm,
                Engine::Symphonia(Box::new(PcmDecoder::try_new(params, &options)?)),
            ),
        };
        let (rate, channels) = match &engine {
            Engine::Opus(_) => (OPUS_RATE, u32::from(extra[9])),
            Engine::Symphonia(d) => {
                // the empty output buffer has what the codec's own data says; MP3 knows it with the first packet
                let buf = d.last_decoded();
                match buf.spec().rate() {
                    0 => (
                        params.sample_rate.unwrap_or(0),
                        params.channels.as_ref().map_or(0, |c| c.count() as u32),
                    ),
                    rate => (rate, buf.spec().channels().count() as u32),
                }
            }
        };
        if rate == 0 || channels == 0 {
            return Err(Error::Damaged);
        }
        Ok(Decoder {
            engine,
            codec,
            rate,
            channels,
            delay,
            native: Vec::new(),
        })
    }

    pub fn codec(&self) -> Codec {
        self.codec
    }

    /// Sample rate of the output.
    pub fn rate(&self) -> u32 {
        self.rate
    }

    /// Channels of the stream. The output has two whatever this says.
    pub fn channels(&self) -> u32 {
        self.channels
    }

    /// Frames at the start of the stream that are not part of the music, where the codec's setup data says so
    /// (Opus). For MP3 the container knows it.
    pub fn delay(&self) -> u32 {
        self.delay
    }

    /// Forgets the past. Call it before the first packet after a jump, then drop the output of
    /// [`Decoder::preroll`] frames: they are not yet right.
    pub fn flush(&mut self) {
        match &mut self.engine {
            Engine::Symphonia(d) => d.reset(),
            Engine::Opus(d) => d.reset(),
        }
    }

    /// Frames to decode ahead of the wanted position after a jump, so that the decoder has settled.
    pub fn preroll(&self) -> u32 {
        match self.codec {
            // the bit reservoir reaches back up to 511 bytes, which can be nine frames at low bit rates
            Codec::Mp3 => 10 * 1152,
            Codec::Vorbis => 8192,
            // 160 ms: RFC 7845 section 4.6 asks for at least 80 ms, but with a steady tone that is still audible
            Codec::Opus => 7680,
            Codec::Aac | Codec::Flac | Codec::Pcm => 0,
        }
    }

    /// Decodes one packet and appends its samples to `out`. Returns the number of frames, which can be 0 (the
    /// first Vorbis packet). After an error the next packet can be tried.
    pub fn decode(&mut self, packet: &[u8], out: &mut Vec<i16>) -> Result<usize, Error> {
        self.decode_trimmed(&PacketRef::new(0, Timestamp::new(0), Duration::ZERO, packet), out)
    }

    /// As [`Decoder::decode`], and leaves out the frames the packet marks as not part of the music.
    pub(crate) fn decode_trimmed(&mut self, packet: &PacketRef, out: &mut Vec<i16>) -> Result<usize, Error> {
        let before = out.len();
        match &mut self.engine {
            Engine::Opus(d) => {
                let pcm = d.decode(packet.data)?;
                let frames = pcm.len() / OUT_CHANNELS;
                let start = (packet.trim_start.get() as usize).min(frames);
                let end = frames.saturating_sub(packet.trim_end.get() as usize).max(start);
                out.extend_from_slice(&pcm[start * OUT_CHANNELS..end * OUT_CHANNELS]);
            }
            Engine::Symphonia(d) => {
                let buf = d.decode_ref(packet)?;
                // rate and layout are read again for each packet: a damaged or chained stream can change them
                let spec = buf.spec();
                if spec.rate() != self.rate {
                    return Err(Error::Unsupported);
                }
                let mask = match spec.channels() {
                    Channels::Positioned(p) => p.bits() as u32,
                    _ => 0,
                };
                let mix = Downmix::new(spec.channels().count(), mask);
                self.native.resize(buf.samples_interleaved(), 0);
                buf.copy_to_slice_interleaved(&mut self.native);
                mix.apply(&self.native, out);
            }
        }
        Ok((out.len() - before) / OUT_CHANNELS)
    }
}

/// The STREAMINFO block of a FLAC config, with or without the file signature and block header before it.
fn stream_info(config: &[u8]) -> Result<&[u8], Error> {
    let block = if config.starts_with(b"fLaC") {
        config.get(8..).unwrap_or(&[])
    } else {
        config
    };
    block.get(..34).ok_or(Error::Damaged)
}
