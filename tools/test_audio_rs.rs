// Host test wrapper for the Rust sound module (rust/c3audio/src/lib.rs), run by tools/audio-test.sh.
// The module calls the C library's snd_* functions (user/lib/audio.c); here a stand-in for the two device
// files answers them, so the calls a Player makes can be checked without a kernel.
#[path = "../rust/c3audio/src/lib.rs"]
mod audio;

pub mod fake_snd {
    use crate::audio::{pack_volume, request, unpack_volume, Position};
    use core::ffi::{c_char, c_int, c_long, c_ulong, c_void};
    use std::ffi::CStr;
    use std::sync::{Mutex, MutexGuard};

    #[derive(Clone, Default)]
    pub struct State {
        pub opens: u32, pub closes: u32, pub resets: u32, pub syncs: u32,
        pub open_error: c_int, pub open_flags: c_int, pub ioctl_error: c_long, pub mixer_write_error: c_long,
        pub rate: i32, pub fixed_rate: i32, pub channels: i32, pub fragment: i32, pub trigger: i32, pub volume: i32,
        pub master: i32, pub mute: i32, pub output: i32,
        pub room: usize, pub nonblock: bool, pub nonblock_full: bool,
        pub written: Vec<u8>,
        pub recorded: Vec<u8>, pub read_error: c_long,
        pub pos: Position,
    }

    static STATE: Mutex<Option<State>> = Mutex::new(None);
    static ONE_TEST: Mutex<()> = Mutex::new(());

    /// Start a test with a fresh device; the guard keeps other tests out until it is dropped.
    pub fn reset() -> MutexGuard<'static, ()> {
        let guard = ONE_TEST.lock().unwrap_or_else(|e| e.into_inner());
        *STATE.lock().unwrap() = Some(State { room: usize::MAX, trigger: 2, volume: 100, ..State::default() });
        guard
    }
    /// A copy of the device's state.
    pub fn state() -> State { STATE.lock().unwrap().clone().unwrap() }
    pub fn set(change: impl FnOnce(&mut State)) { change(STATE.lock().unwrap().as_mut().unwrap()) }

    const DSP: c_int = 7;
    const MIXER: c_int = 9;

    #[no_mangle]
    pub unsafe extern "C" fn snd_open(path: *const c_char, flags: c_int) -> c_int {
        let path = CStr::from_ptr(path).to_str().unwrap();
        let mut g = STATE.lock().unwrap();
        let s = g.as_mut().unwrap();
        s.opens += 1;
        if s.open_error != 0 { return s.open_error; }
        s.open_flags = flags;
        match path { "/dev/dsp" => DSP, "/dev/mixer" => MIXER, _ => -2 }
    }

    #[no_mangle]
    pub unsafe extern "C" fn snd_ioctl(fd: c_int, req: c_ulong, arg: *mut c_void) -> c_long {
        let mut g = STATE.lock().unwrap();
        let s = g.as_mut().unwrap();
        let int = arg as *mut i32;
        let ring = if s.fragment != 0 { (s.fragment >> 16) as usize * 4096 } else { 16384 };
        if fd == MIXER {
            match req as u32 {
                request::MIXER_READ_VOLUME => *int = pack_volume(s.master as u8),
                request::MIXER_WRITE_VOLUME => {
                    if s.mixer_write_error != 0 { return s.mixer_write_error; }
                    s.master = unpack_volume(*int) as i32;
                }
                request::MIXER_READ_MUTE => *int = s.mute,
                request::MIXER_WRITE_MUTE => {
                    if s.mixer_write_error != 0 { return s.mixer_write_error; }
                    s.mute = (*int != 0) as i32;
                }
                request::MIXER_READ_MIC => *int = pack_volume(80),
                request::MIXER_READ_OUTPUT => *int = s.output,
                _ => return -25,
            }
            return 0;
        }
        if s.ioctl_error != 0 { return s.ioctl_error; }
        match req as u32 {
            request::DSP_SPEED => { s.rate = if s.fixed_rate != 0 { s.fixed_rate } else { *int }; *int = s.rate; }
            request::DSP_CHANNELS => s.channels = *int,
            request::DSP_SETFRAGMENT => s.fragment = *int,
            request::DSP_SETTRIGGER => s.trigger = *int,
            request::DSP_SETPLAYVOL => s.volume = unpack_volume(*int) as i32,
            request::DSP_GETPLAYVOL => *int = pack_volume(s.volume as u8),
            request::DSP_RESET => { s.resets += 1; s.written.clear(); }
            request::DSP_SYNC => s.syncs += 1,
            request::DSP_GETPOS => *(arg as *mut Position) = s.pos,
            request::DSP_GETOUTPUT => *int = s.output,
            request::DSP_GETISPACE => {
                let info = [0, 16, (ring / 16) as i32, s.recorded.len() as i32];
                core::ptr::copy_nonoverlapping(info.as_ptr(), int, 4);
            }
            request::DSP_GETOSPACE => {
                let free = ring - s.written.len();
                let info = [(free / (ring / 16)) as i32, 16, (ring / 16) as i32, free as i32];
                core::ptr::copy_nonoverlapping(info.as_ptr(), int, 4);
            }
            _ => return -25,
        }
        0
    }

    #[no_mangle]
    pub unsafe extern "C" fn snd_write(_fd: c_int, buf: *const c_void, n: c_ulong) -> c_long {
        let mut g = STATE.lock().unwrap();
        let s = g.as_mut().unwrap();
        if s.nonblock && s.nonblock_full { return -11; }
        let take = (n as usize).min(s.room);
        s.written.extend_from_slice(core::slice::from_raw_parts(buf as *const u8, take));
        s.room -= take;
        take as c_long
    }

    #[no_mangle]
    pub unsafe extern "C" fn snd_read(_fd: c_int, buf: *mut c_void, n: c_ulong) -> c_long {
        let mut g = STATE.lock().unwrap();
        let s = g.as_mut().unwrap();
        if s.read_error != 0 { return s.read_error; }
        if s.recorded.is_empty() { return if s.nonblock { -11 } else { 0 }; }
        let take = (n as usize).min(s.recorded.len());
        core::ptr::copy_nonoverlapping(s.recorded.as_ptr(), buf as *mut u8, take);
        s.recorded.drain(..take);
        take as c_long
    }

    #[no_mangle]
    pub unsafe extern "C" fn snd_set_nonblock(_fd: c_int, on: c_int) -> c_int {
        set(|s| s.nonblock = on != 0);
        0
    }

    #[no_mangle]
    pub unsafe extern "C" fn snd_close(_fd: c_int) { set(|s| s.closes += 1) }
}
