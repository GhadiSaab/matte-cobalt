mod render;
use matte_sdk::{App, Event, Intent, Rect, Waker};
use std::ffi::{c_char, c_int, c_void, CString};
use std::os::fd::{AsFd, BorrowedFd, FromRawFd, OwnedFd};
use std::sync::atomic::{AtomicBool, Ordering};
use std::sync::mpsc::RecvTimeoutError;
use std::sync::{atomic, Mutex, OnceLock};
use std::time::{Duration, Instant};

const SB_KEY_RETURN: c_int = 0x0D;
const SB_KEY_ESCAPE: c_int = 0x1B;
const SB_KEY_LEFT: c_int = 0x25;
const SB_KEY_UP: c_int = 0x26;
const SB_KEY_RIGHT: c_int = 0x27;
const SB_KEY_DOWN: c_int = 0x28;
const SB_KEY_MEDIA_PLAY_PAUSE: c_int = 0xB3;
const SB_KEY_MEDIA_FAST_FORWARD: c_int = 0xE4;
const SB_KEY_MEDIA_REWIND: c_int = 0xE3;

type CobaltFrameCallback =
    extern "C" fn(user_data: *mut c_void, rgba: *const u8, width: u32, height: u32);

type CobaltDmabufCallback = extern "C" fn(
    user_data: *mut c_void,
    buffer_index: c_int,
    dmabuf_fd: c_int,
    width: u32,
    height: u32,
    fourcc: u32,
    modifier: u64,
    offset: u32,
    pitch: u32,
    is_new: bool,
);

/// Prototype (poc/punch-out): what the player asks of Matte's player.
type CobaltStreamCallback = extern "C" fn(
    user_data: *mut c_void,
    op: c_int,
    video_fd: c_int,
    audio_fd: c_int,
    audio_offset_ms: i64,
    stream: u32,
);

const MATTE_STREAM_OPEN: c_int = 0;
const MATTE_STREAM_PLAY: c_int = 1;
const MATTE_STREAM_PAUSE: c_int = 2;
const MATTE_STREAM_CLOSE: c_int = 3;
const MATTE_STREAM_EVENT_PROGRESS: c_int = 0;
const MATTE_STREAM_EVENT_ENDED: c_int = 1;
const MATTE_VIDEO_H264: u32 = 1 << 0;
const MATTE_VIDEO_VP9: u32 = 1 << 1;
const MATTE_VIDEO_VP9_HDR: u32 = 1 << 2;
const MATTE_VIDEO_AV1: u32 = 1 << 3;
const MATTE_VIDEO_VP8: u32 = 1 << 4;

#[derive(Debug, Clone, Copy, PartialEq, Eq)]
struct VideoCaps {
    max_width: u32,
    max_height: u32,
    max_fps: u32,
    codecs: u32,
}

/// Choose advertised video capabilities from Matte's reported decoders
/// (decision 0067). Hardware VP9/AV1 keeps full 4K60 and HDR; software-only
/// VP9 (e.g. Raspberry Pi 5) caps at 1440p60 8-bit SDR and avoids software
/// AV1 when VP9 is available.
fn video_caps(pi3: bool, decoders: Option<&matte_sdk::player::Decoders>) -> VideoCaps {
    if pi3 {
        return VideoCaps {
            max_width: 1920,
            max_height: 1080,
            max_fps: 30,
            codecs: MATTE_VIDEO_H264,
        };
    }
    let Some(decoders) = decoders else {
        return VideoCaps {
            max_width: 3840,
            max_height: 2160,
            max_fps: 60,
            codecs: MATTE_VIDEO_H264
                | MATTE_VIDEO_VP9
                | MATTE_VIDEO_VP9_HDR
                | MATTE_VIDEO_AV1
                | MATTE_VIDEO_VP8,
        };
    };
    let find = |name: &str| decoders.video.iter().find(|c| c.codec == name);
    let has_hw = |name: &str| find(name).is_some_and(|c| !c.hardware.is_empty());
    let has_any = |name: &str| find(name).is_some_and(|c| !c.hardware.is_empty() || c.software);

    let vp9_hw = has_hw("vp9");
    let av1_hw = has_hw("av1");
    let allow_h264 = has_any("h264");
    let allow_vp9 = has_any("vp9");
    let allow_vp8 = has_any("vp8");
    // Avoid software AV1 (dav1d) when VP9 is available: it is much slower on
    // CPU and YouTube prefers AV1 over VP9 when both are advertised.
    let allow_av1 = av1_hw || (!allow_vp9 && has_any("av1"));
    // Only advertise 10-bit/HDR VP9 when hardware decodes VP9 profile 2 (or
    // does not restrict profiles). Software 10-bit VP9 cannot sustain 1440p60
    // on Pi 5 and Cobalt plays in SDR on Matte.
    let allow_vp9_hdr = vp9_hw
        && find("vp9").is_some_and(|c| {
            c.hardware.iter().any(|h| {
                h.profiles
                    .as_ref()
                    .is_none_or(|ps| ps.iter().any(|p| p == "2" || p.eq_ignore_ascii_case("profile2")))
            })
        });

    let mut codecs = 0;
    if allow_h264 {
        codecs |= MATTE_VIDEO_H264;
    }
    if allow_vp9 {
        codecs |= MATTE_VIDEO_VP9;
    }
    if allow_vp9_hdr {
        codecs |= MATTE_VIDEO_VP9_HDR;
    }
    if allow_av1 {
        codecs |= MATTE_VIDEO_AV1;
    }
    if allow_vp8 {
        codecs |= MATTE_VIDEO_VP8;
    }

    let (max_width, max_height) = if vp9_hw || av1_hw {
        let mut hw_w = 0u32;
        let mut hw_h = 0u32;
        let mut unbounded = false;
        for name in ["vp9", "av1"] {
            if let Some(c) = find(name) {
                for h in &c.hardware {
                    match (h.max_width, h.max_height) {
                        (Some(w), Some(h)) if w > 0 && h > 0 => {
                            hw_w = hw_w.max(w as u32);
                            hw_h = hw_h.max(h as u32);
                        }
                        _ => unbounded = true,
                    }
                }
            }
        }
        if unbounded || hw_w == 0 || hw_h == 0 {
            (3840, 2160)
        } else {
            (hw_w.min(3840).max(1920), hw_h.min(2160).max(1080))
        }
    } else if allow_vp9 {
        // Software VP9 on CPU (e.g. Raspberry Pi 5): 1440p60 sustains 0 drops;
        // 4K30/4K60 exceeds CPU decode throughput.
        (2560, 1440)
    } else {
        (1920, 1080)
    };

    VideoCaps {
        max_width,
        max_height,
        max_fps: 60,
        codecs,
    }
}

#[cfg(test)]
mod video_caps_tests {
    use super::*;
    use matte_sdk::player::{CodecDecoders, Decoders, HardwareDecoder};

    fn sw(codec: &str) -> CodecDecoders {
        CodecDecoders {
            codec: codec.into(),
            hardware: vec![],
            software: true,
        }
    }

    fn hw(codec: &str, profiles: Option<&[&str]>, max: Option<(i64, i64)>) -> CodecDecoders {
        CodecDecoders {
            codec: codec.into(),
            hardware: vec![HardwareDecoder {
                api: "VA-API".into(),
                profiles: profiles.map(|ps| ps.iter().map(|s| (*s).into()).collect()),
                max_width: max.map(|m| m.0),
                max_height: max.map(|m| m.1),
            }],
            software: true,
        }
    }

    #[test]
    fn pi3_stays_at_1080p30_h264() {
        let caps = video_caps(true, None);
        assert_eq!(
            caps,
            VideoCaps {
                max_width: 1920,
                max_height: 1080,
                max_fps: 30,
                codecs: MATTE_VIDEO_H264,
            }
        );
    }

    #[test]
    fn missing_decoders_falls_back_to_4k60_all_codecs() {
        let caps = video_caps(false, None);
        assert_eq!((caps.max_width, caps.max_height, caps.max_fps), (3840, 2160, 60));
        assert_ne!(caps.codecs & MATTE_VIDEO_VP9, 0);
        assert_ne!(caps.codecs & MATTE_VIDEO_VP9_HDR, 0);
        assert_ne!(caps.codecs & MATTE_VIDEO_AV1, 0);
        assert_ne!(caps.codecs & MATTE_VIDEO_H264, 0);
    }

    #[test]
    fn rpi5_software_vp9_caps_at_1440p60_sdr_without_av1() {
        let dec = Decoders {
            video: vec![
                CodecDecoders {
                    codec: "hevc".into(),
                    hardware: vec![HardwareDecoder {
                        api: "V4L2 request".into(),
                        profiles: None,
                        max_width: Some(4096),
                        max_height: Some(2176),
                    }],
                    software: false,
                },
                sw("h264"),
                sw("vp9"),
                sw("av1"),
                sw("vp8"),
            ],
            audio: vec![],
        };
        let caps = video_caps(false, Some(&dec));
        assert_eq!(
            caps,
            VideoCaps {
                max_width: 2560,
                max_height: 1440,
                max_fps: 60,
                codecs: MATTE_VIDEO_H264 | MATTE_VIDEO_VP9 | MATTE_VIDEO_VP8,
            }
        );
    }

    #[test]
    fn hardware_vp9_and_av1_keep_4k60_hdr() {
        let dec = Decoders {
            video: vec![
                hw("h264", None, Some((4096, 4096))),
                hw("vp9", Some(&["0", "2"]), Some((4096, 4096))),
                hw("av1", Some(&["main"]), Some((8192, 4320))),
            ],
            audio: vec![],
        };
        let caps = video_caps(false, Some(&dec));
        assert_eq!((caps.max_width, caps.max_height, caps.max_fps), (3840, 2160, 60));
        assert_ne!(caps.codecs & MATTE_VIDEO_VP9, 0);
        assert_ne!(caps.codecs & MATTE_VIDEO_VP9_HDR, 0);
        assert_ne!(caps.codecs & MATTE_VIDEO_AV1, 0);
        assert_ne!(caps.codecs & MATTE_VIDEO_H264, 0);
    }

    #[test]
    fn hardware_vp9_profile0_only_avoids_sw_av1_and_vp9_hdr() {
        let dec = Decoders {
            video: vec![
                hw("h264", None, Some((4096, 4096))),
                hw("vp9", Some(&["0"]), Some((4096, 4096))),
                sw("av1"),
            ],
            audio: vec![],
        };
        let caps = video_caps(false, Some(&dec));
        assert_eq!(
            caps,
            VideoCaps {
                max_width: 3840,
                max_height: 2160,
                max_fps: 60,
                codecs: MATTE_VIDEO_H264 | MATTE_VIDEO_VP9,
            }
        );
    }

    #[test]
    fn disabled_software_vp9_falls_back_to_available_codecs() {
        let dec = Decoders {
            video: vec![
                sw("h264"),
                CodecDecoders {
                    codec: "vp9".into(),
                    hardware: vec![],
                    software: false,
                },
                sw("av1"),
            ],
            audio: vec![],
        };
        let caps = video_caps(false, Some(&dec));
        assert_eq!(
            caps,
            VideoCaps {
                max_width: 1920,
                max_height: 1080,
                max_fps: 60,
                codecs: MATTE_VIDEO_H264 | MATTE_VIDEO_AV1,
            }
        );
    }
}

enum StreamCmd {
    Open {
        video: Option<OwnedFd>,
        audio: Option<OwnedFd>,
        audio_offset_ms: i64,
        stream: u32,
    },
    Play,
    Pause,
    Close,
}

#[repr(C)]
struct CobaltConfig {
    lib_path: *const c_char,
    content_dir: *const c_char,
    font_dir: *const c_char,
    font_cfg_dir: *const c_char,
    cache_dir: *const c_char,
    storage_dir: *const c_char,
    url: *const c_char,
    render_node: *const c_char,
    width: u32,
    height: u32,
    video_pixel_ratio: f32,
    pi3: bool,
    video_max_width: u32,
    video_max_height: u32,
    video_max_fps: u32,
    video_codecs: u32,
    wake: extern "C" fn(),
    on_frame: Option<CobaltFrameCallback>,
    on_dmabuf: Option<CobaltDmabufCallback>,
    on_stream: Option<CobaltStreamCallback>,
    on_bounds: extern "C" fn(*mut c_void, c_int, c_int, c_int, c_int),
    on_offline: extern "C" fn(),
    on_speed: extern "C" fn(),
    user_data: *mut c_void,
}

extern "C" {
    fn matte_cobalt_catch_term(stop: extern "C" fn()) -> bool;
    fn matte_cobalt_start(cfg: *const CobaltConfig) -> bool;
    fn matte_cobalt_dispatch() -> u64;
    fn matte_cobalt_visibility(visible: bool, suspended: bool);
    fn matte_cobalt_link(uri: *const c_char);
    fn matte_cobalt_video_ratio(ratio: f32);
    fn matte_cobalt_send_key(sb_key: c_int);
    fn matte_cobalt_release_buffer(buffer_index: c_int);
    fn matte_cobalt_on_vsync();
    fn matte_cobalt_stop();
    fn matte_cobalt_stop_requested() -> bool;
    fn matte_cobalt_stream_event(
        kind: c_int,
        position_ms: i64,
        paused: bool,
        finished: bool,
        dropped: i64,
        error: *const c_char,
    );
    fn matte_cobalt_stream_refused(stream: u32, error: *const c_char);
}

// Evergreen and the pipe writers may call back from worker threads until process exit.
static WAKER: OnceLock<Waker> = OnceLock::new();
static FRAMES: OnceLock<Mutex<FrameBuf>> = OnceLock::new();
extern "C" fn wake() {
    if let Some(w) = WAKER.get() {
        w.wake();
    }
}

/// SIGTERM or SIGINT came: leave as if Matte had said Stop.
static TERM: AtomicBool = AtomicBool::new(false);
extern "C" fn terminate() {
    TERM.store(true, Ordering::Release);
    wake();
}

struct PendingDmabuf {
    rendered: Instant,
    buffer_index: usize,
    submitted: bool,
    dmabuf_fd: c_int,
    width: u32,
    height: u32,
    fourcc: u32,
    modifier: u64,
    offset: u32,
    pitch: u32,
}

impl Drop for PendingDmabuf {
    fn drop(&mut self) {
        // Once committed, only the shell's Released event can return the slot.
        if !self.submitted {
            unsafe { matte_cobalt_release_buffer(self.buffer_index as c_int) };
        }
    }
}

struct FrameBuf {
    rgba: Vec<u8>,
    width: u32,
    height: u32,
    dirty: bool,
    attached: [bool; 3],
    superseded: u64,
    pending_dmabuf: Option<PendingDmabuf>,
    /// The player's requests, for the main loop (which owns the App).
    stream: Vec<StreamCmd>,
    /// The video's place, and when the first change not yet applied came.
    bounds: Option<(Rect, Instant)>,
}

extern "C" fn on_cobalt_frame(user_data: *mut c_void, rgba: *const u8, width: u32, height: u32) {
    if rgba.is_null() || width == 0 || height == 0 {
        return;
    }
    let fb = unsafe { &*(user_data as *const Mutex<FrameBuf>) };
    let mut guard = fb.lock().unwrap();
    let len = (width as usize) * (height as usize) * 4;
    let src = unsafe { std::slice::from_raw_parts(rgba, len) };
    if guard.rgba.len() != len {
        guard.rgba.resize(len, 0);
    }
    // GL places the bottom row first. Flip during the only staging copy.
    let stride = width as usize * 4;
    for (row, pixels) in guard
        .rgba
        .chunks_exact_mut(stride)
        .zip(src.rchunks_exact(stride))
    {
        row.copy_from_slice(pixels);
    }
    guard.width = width;
    guard.height = height;
    if !guard.dirty {
        wake();
    }
    guard.dirty = true;
}

extern "C" fn on_cobalt_dmabuf(
    user_data: *mut c_void,
    buffer_index: c_int,
    dmabuf_fd: c_int,
    width: u32,
    height: u32,
    fourcc: u32,
    modifier: u64,
    offset: u32,
    pitch: u32,
    is_new: bool,
) {
    let fb = unsafe { &*(user_data as *const Mutex<FrameBuf>) };
    let mut guard = fb.lock().unwrap();
    let index = buffer_index as usize;
    if is_new {
        guard.attached[index] = false;
    }
    if guard.pending_dmabuf.is_some() {
        guard.superseded += 1;
    } else {
        wake();
    }
    guard.pending_dmabuf = Some(PendingDmabuf {
        rendered: Instant::now(),
        submitted: false,
        buffer_index: buffer_index as usize,
        dmabuf_fd,
        width,
        height,
        fourcc,
        modifier,
        offset,
        pitch,
    });
}

extern "C" fn on_cobalt_stream(
    user_data: *mut c_void,
    op: c_int,
    video_fd: c_int,
    audio_fd: c_int,
    audio_offset_ms: i64,
    stream: u32,
) {
    let fb = unsafe { &*(user_data as *const Mutex<FrameBuf>) };
    // The read ends are ours from here on.
    let owned = |fd: c_int| (fd >= 0).then(|| unsafe { OwnedFd::from_raw_fd(fd) });
    let cmd = match op {
        MATTE_STREAM_OPEN => StreamCmd::Open {
            video: owned(video_fd),
            audio: owned(audio_fd),
            audio_offset_ms,
            stream,
        },
        MATTE_STREAM_PLAY => StreamCmd::Play,
        MATTE_STREAM_PAUSE => StreamCmd::Pause,
        MATTE_STREAM_CLOSE => StreamCmd::Close,
        _ => return,
    };
    let mut guard = fb.lock().unwrap();
    if matches!(cmd, StreamCmd::Open { .. } | StreamCmd::Close) {
        guard.bounds = None;
    }
    guard.stream.push(cmd);
    wake();
}

/// How long a new place for the video waits for the frame drawn with it. A
/// still page may draw none.
const BOUNDS_WAIT: Duration = Duration::from_millis(100);

// Coalesce animation updates until the next graphics swap.
extern "C" fn on_bounds(user_data: *mut c_void, x: i32, y: i32, w: i32, h: i32) {
    let fb = unsafe { &*(user_data as *const Mutex<FrameBuf>) };
    let mut guard = fb.lock().unwrap();
    let since = guard.bounds.as_ref().map(|(_, since)| *since);
    guard.bounds = render::bounds((guard.width, guard.height), (x, y, w, h))
        .map(|rect| (rect, since.unwrap_or_else(Instant::now)));
    if since.is_none() && guard.bounds.is_some() {
        wake(); // the main loop looks when they are due
    }
}

/// When to apply the video's new place if no frame does first.
fn bounds_due(fb: &Mutex<FrameBuf>) -> Option<Instant> {
    let guard = fb.lock().unwrap();
    guard.bounds.as_ref().map(|(_, since)| *since + BOUNDS_WAIT)
}

#[test]
fn bounds_wait_from_the_first_change() {
    let fb = Mutex::new(FrameBuf {
        rgba: Vec::new(),
        width: 1920,
        height: 1080,
        dirty: false,
        attached: [false; 3],
        superseded: 0,
        pending_dmabuf: None,
        stream: Vec::new(),
        bounds: None,
    });
    let ud = std::ptr::from_ref(&fb) as *mut c_void;
    assert_eq!(bounds_due(&fb), None);
    on_bounds(ud, 0, 0, 960, 540);
    let due = bounds_due(&fb).unwrap();
    // An animation must not put it off for ever, and the last change wins.
    std::thread::sleep(Duration::from_millis(2));
    on_bounds(ud, 0, 0, 0, 0);
    assert_eq!(bounds_due(&fb), Some(due));
    let (rect, _) = fb.lock().unwrap().bounds.take().unwrap();
    assert_eq!((rect.x, rect.y, rect.w, rect.h), (0, 0, 10000, 10000));
}

fn apply_bounds(app: &App, fb: &Mutex<FrameBuf>) {
    let bounds = {
        let mut guard = fb.lock().unwrap();
        if !guard.stream.is_empty() {
            return;
        }
        guard.bounds.take()
    };
    if let Some((rect, _)) = bounds {
        if let Err(e) = app.stream_bounds(rect) {
            // Older shells play full screen and do not expose frame totals.
            eprintln!("[matte-cobalt] stream bounds unavailable: {e:?}");
        }
    }
}

fn run_stream(app: &App, cmd: StreamCmd) {
    let r = match cmd {
        StreamCmd::Open {
            video,
            audio,
            audio_offset_ms,
            stream,
        } => {
            let r = app.open_stream(
                video.as_ref().map(|f| f.as_fd()),
                audio.as_ref().map(|f| f.as_fd()),
                audio_offset_ms,
            );
            if let Err(e) = &r {
                let error = format!("Matte's player: {e:?}").replace('\0', " ");
                let error = CString::new(error).unwrap();
                unsafe { matte_cobalt_stream_refused(stream, error.as_ptr()) };
            }
            r
        }
        StreamCmd::Play => {
            eprintln!("[matte-cobalt] stream: play");
            app.stream_play()
        }
        StreamCmd::Pause => {
            eprintln!("[matte-cobalt] stream: pause");
            app.stream_pause()
        }
        StreamCmd::Close => {
            eprintln!("[matte-cobalt] stream: close");
            app.close_stream()
        }
    };
    if let Err(e) = r {
        // Only Matte's own events say that a stream ended: one it couldn't
        // play, hold or close is still there.
        eprintln!("[matte-cobalt] stream: {e:?}");
    }
}

/// Matte's player's news about the stream, for the Starboard player.
fn follow_player(app: &App) {
    let events = match app.player_events() {
        Ok(e) => e,
        Err(e) => {
            eprintln!("[matte-cobalt] no player events: {e:?}");
            return;
        }
    };
    std::thread::spawn(move || {
        for ev in events {
            if ev.url != "stream" {
                continue;
            }
            match ev.kind {
                matte_sdk::player::EventKind::Progress => unsafe {
                    matte_cobalt_stream_event(
                        MATTE_STREAM_EVENT_PROGRESS,
                        ev.position_ms,
                        ev.paused.unwrap_or(false),
                        false,
                        ev.dropped_frames.unwrap_or(-1),
                        std::ptr::null(),
                    )
                },
                matte_sdk::player::EventKind::Ended => {
                    let error = ev
                        .error
                        .map(|e| CString::new(e.replace('\0', " ")).unwrap());
                    unsafe {
                        matte_cobalt_stream_event(
                            MATTE_STREAM_EVENT_ENDED,
                            ev.position_ms,
                            false,
                            ev.finished.unwrap_or(false),
                            -1,
                            error.as_ref().map_or(std::ptr::null(), |e| e.as_ptr()),
                        )
                    }
                }
            }
        }
        eprintln!("[matte-cobalt] player events ended");
    });
}

fn map_action(name: &str) -> Option<c_int> {
    match name {
        "up" => Some(SB_KEY_UP),
        "down" => Some(SB_KEY_DOWN),
        "left" => Some(SB_KEY_LEFT),
        "right" => Some(SB_KEY_RIGHT),
        "ok" => Some(SB_KEY_RETURN),
        "back" => Some(SB_KEY_ESCAPE),
        "play_pause" | "play-pause" | "play" | "pause" => Some(SB_KEY_MEDIA_PLAY_PAUSE),
        "fast_forward" | "fast-forward" => Some(SB_KEY_MEDIA_FAST_FORWARD),
        "stop" => Some(0xB2), // kSbKeyMediaStop
        "channel-up" => Some(0x1AB),
        "channel-down" => Some(0x1AC),
        "rewind" => Some(SB_KEY_MEDIA_REWIND),
        _ => None,
    }
}

const TV_URL: &str = "https://www.youtube.com/tv";

/// The link with its scheme and host as YouTube writes them. Matte routes
/// `HTTPS://WWW.YouTube.com:443/tv` here too: a URI's scheme and host have no
/// case, and 443 is the port https has anyway.
fn canonical_origin(uri: String) -> String {
    let Some((scheme, rest)) = uri.split_once("://") else {
        return uri;
    };
    let end = rest.find(['/', '?', '#']).unwrap_or(rest.len());
    let (host, tail) = rest.split_at(end);
    let host = host.strip_suffix(":443").unwrap_or(host);
    if scheme.eq_ignore_ascii_case("https") && host.eq_ignore_ascii_case("www.youtube.com") {
        format!("https://www.youtube.com{tail}")
    } else {
        uri
    }
}

#[test]
fn origins_in_any_case_and_with_the_port() {
    for origin in [
        "https://www.youtube.com",
        "HTTPS://WWW.YOUTUBE.COM",
        "https://www.youtube.com:443",
        "Https://www.YouTube.com:443",
    ] {
        // What follows the host has a case, and keeps it.
        let uri = canonical_origin(format!("{origin}/tv?v=AbC"));
        assert_eq!(uri, "https://www.youtube.com/tv?v=AbC");
        assert!(launch_uri(&uri));
    }
    for other in [
        "http://www.youtube.com/tv",
        "https://www.youtube.com:8443/tv",
        "https://www.youtube.com:443:443/tv",
        "https://me@www.youtube.com/tv",
        "https://www.youtube.com.example.org/tv",
        "https://example.org/https://www.youtube.com/tv",
        "https://WWW.YOUTUBE.COM/TV",
        "tv",
    ] {
        assert!(!launch_uri(&canonical_origin(other.into())), "{other}");
    }
}

fn launch_uri(uri: &str) -> bool {
    if uri.contains('\0') {
        return false;
    }
    if cfg!(debug_assertions) && uri.starts_with("http://127.0.0.1:") {
        return uri
            .strip_prefix("http://127.0.0.1:")
            .and_then(|s| s.strip_suffix('/'))
            .is_some_and(|port| port.parse::<u16>().is_ok());
    }
    uri.strip_prefix(TV_URL)
        .is_some_and(|tail| tail.is_empty() || tail.starts_with(['/', '?', '#']))
        && stays_in_path(uri)
}

/// Whether Evergreen loads the path as it is written. It resolves `..`, also
/// percent-encoded, takes a backslash for a slash and drops tabs and line
/// breaks: any of these could lead out of /tv, to a page that never leaves the
/// splash screen.
fn stays_in_path(uri: &str) -> bool {
    let path = uri.split(['?', '#']).next().unwrap_or_default();
    let lower = path.to_ascii_lowercase();
    !uri.contains(|c: char| c.is_ascii_control())
        && !path.contains('\\')
        && !["%2e", "%2f", "%5c"].iter().any(|e| lower.contains(e))
        && !path.split('/').any(|segment| matches!(segment, "." | ".."))
}

#[test]
fn links_stay_under_tv() {
    for tail in [
        "/../robots.txt",
        "/..",
        "/./../robots.txt",
        "/a/../../robots.txt",
        "/%2e%2E/robots.txt",
        "/.%2e/robots.txt",
        "/..%2Frobots.txt",
        "/..%5crobots.txt",
        "/..\\robots.txt",
        "/.\t./robots.txt",
        "/.\n./robots.txt",
        "/../robots.txt?v=x",
    ] {
        assert!(!launch_uri(&format!("{TV_URL}{tail}")), "{tail:?}");
    }
    // Only the path is resolved, and dots within a name are only a name.
    for tail in ["", "/", "/a..b", "?v=x&u=%2F..%2e/../", "#/watch?v=../x"] {
        assert!(launch_uri(&format!("{TV_URL}{tail}")), "{tail:?}");
    }
}

#[test]
fn only_tv_links() {
    assert!(launch_uri("https://www.youtube.com/tv#/watch"));
    assert!(!launch_uri("https://www.youtube.com/tvx"));
    assert!(!launch_uri("https://www.youtube.com.example.org/tv"));
    assert!(!launch_uri("https://www.youtube.com/tv\0"));
}

/// YouTube reads a link given to it while it runs from the query only
/// (`/tv?v=x`). The address it shows itself, `/tv#/watch?v=x`, opens nothing
/// and leaves a playing video black: write it as the query.
fn query_link(uri: &str) -> String {
    let Some((page, watch)) = uri.split_once("#/watch") else {
        return uri.into();
    };
    if !matches!(watch.as_bytes().first(), None | Some(b'?')) {
        return uri.into();
    }
    let (path, query) = page.split_once('?').unwrap_or((page, ""));
    let path = path.trim_end_matches('/');
    let watch = watch.trim_start_matches('?');
    match (query, watch) {
        ("", "") => path.into(),
        ("", q) | (q, "") => format!("{path}?{q}"),
        (q, w) => format!("{path}?{q}&{w}"),
    }
}

#[test]
fn watch_links_become_queries() {
    for (from, to) in [
        ("#/watch?v=AbC", "?v=AbC"),
        ("/#/watch?v=AbC&t=30", "?v=AbC&t=30"),
        ("?launch=voice#/watch?v=AbC", "?launch=voice&v=AbC"),
        ("?v=AbC#/watch", "?v=AbC"),
        ("#/watch", ""),
        // Not a video's address: as they are.
        ("?v=AbC", "?v=AbC"),
        ("", ""),
        ("#/watchlist?v=AbC", "#/watchlist?v=AbC"),
        ("#/browse?c=AbC", "#/browse?c=AbC"),
    ] {
        assert_eq!(
            query_link(&format!("{TV_URL}{from}")),
            format!("{TV_URL}{to}")
        );
    }
}

const GPU_REQUIRED: &str = "Cobalt needs GPU acceleration. Enable 3D graphics and try again.";

const OFFLINE: &str =
    "Cobalt can’t connect. Check the network in Settings, or press Back to leave.";

/// Evergreen couldn't load the page, and the viewer isn't told yet.
static PAGE_FAILED: atomic::AtomicBool = atomic::AtomicBool::new(false);
extern "C" fn on_offline() {
    PAGE_FAILED.store(true, atomic::Ordering::Release);
    wake();
}

const NORMAL_SPEED: &str = "Cobalt plays videos at normal speed only.";

/// The page asked for another speed, and the viewer isn't told yet.
static OTHER_SPEED: atomic::AtomicBool = atomic::AtomicBool::new(false);
extern "C" fn on_speed() {
    OTHER_SPEED.store(true, atomic::Ordering::Release);
    wake();
}

fn launch_error(app: &App, message: &str, detail: impl std::fmt::Debug) {
    eprintln!("[matte-cobalt] {message} {detail:?}");
    if let Err(err) = app.notify(message, matte_sdk::Tone::Warning, true) {
        eprintln!("[matte-cobalt] notification failed: {err:?}");
    }
    let _ = app.request_quit();
}

fn main() {
    if !unsafe { matte_cobalt_catch_term(terminate) } {
        eprintln!("[matte-cobalt] can't handle SIGTERM");
    }
    let app = App::connect().expect("failed to connect to Matte system APIs");
    let _ = WAKER.set(app.waker());

    let mut initial_url = String::from(TV_URL);
    let (w, h) = loop {
        if TERM.load(Ordering::Acquire) {
            return;
        }
        match app.next_event() {
            Some(Event::Resize(w, h)) if w > 0 && h > 0 => break (w, h),
            Some(Event::Open(Intent::Launch)) => {}
            Some(Event::Open(Intent::Uri(uri))) => {
                let uri = canonical_origin(uri);
                if launch_uri(&uri) {
                    initial_url = uri;
                }
            }
            Some(Event::Closed | Event::Stop) | None => return,
            _ => {}
        }
    };

    let pi3 = std::env::var("MATTE_BOARD").as_deref() == Ok("rpi3");
    let decoders = match app.decoders() {
        Ok(d) => Some(d),
        Err(e) => {
            eprintln!("[matte-cobalt] decoders unavailable, using defaults: {e:?}");
            None
        }
    };
    let caps = video_caps(pi3, decoders.as_ref());
    let profile = std::env::var("COBALT_UI").unwrap_or_default();
    let profile = match profile.as_str() {
        "" | "auto" if pi3 => "720p",
        other => other,
    };
    let (max_w, max_h) = (caps.max_width, caps.max_height);
    let (render_w, render_h) = render::size(w, h, profile);
    // Keep the allocated UI surface stable across display mode changes.
    // YouTube offers no quality above the screen size it is told. Report the
    // box's sustainable video ceiling whatever the TV, as Matte scales the
    // video down to fit; a Pi 3 can't decode that much and keeps the TV's own size.
    let output_ratio = |w: u32, h: u32| {
        let (w, h) = if pi3 {
            (w.min(max_w), h.min(max_h))
        } else {
            (max_w, max_h)
        };
        (w as f32 / render_w as f32).min(h as f32 / render_h as f32)
    };
    let video_ratio = output_ratio(w, h);
    let mut pending_ratio = None;
    let mut pending_link = None;
    let mut stats =
        (std::env::var("COBALT_STATS").as_deref() == Ok("1")).then(render::Stats::default);
    let software = option_env!("MATTE_COBALT_CPU_UI") == Some("1");
    let render_node = if software {
        None
    } else {
        match app.render_node() {
            Ok(Some(node)) => Some(node),
            Ok(None) => return launch_error(&app, GPU_REQUIRED, "no render node"),
            Err(err) => {
                return launch_error(
                    &app,
                    "Cobalt couldn’t check graphics support. Check for Matte updates.",
                    err,
                );
            }
        }
    };
    eprintln!(
        "[matte-cobalt] stage {w}x{h}, UI {render_w}x{render_h}, video max {}x{}@{} codecs=0x{:x}, video ratio {video_ratio}, GPU {render_node:?}",
        caps.max_width, caps.max_height, caps.max_fps, caps.codecs
    );
    let mut gpu_surface = if render_node.is_some() {
        match app.create_gpu_surface(render_w, render_h) {
            Ok(surface) => Some(surface),
            Err(err) => {
                return launch_error(
                    &app,
                    "Cobalt couldn’t start the display. Restart Matte and try again.",
                    err,
                );
            }
        }
    } else {
        None
    };
    let mut cpu_surface = if gpu_surface.is_none() {
        Some(
            app.create_surface(render_w, render_h)
                .expect("failed to create Matte CPU surface"),
        )
    } else {
        None
    };

    let frame_buf = FRAMES.get_or_init(|| {
        Mutex::new(FrameBuf {
            attached: [false; 3],
            superseded: 0,
            rgba: Vec::new(),
            width: render_w,
            height: render_h,
            dirty: false,
            pending_dmabuf: None,
            stream: Vec::new(),
            bounds: None,
        })
    });
    let cb_ptr = std::ptr::from_ref(frame_buf);

    let lib_path = CString::new("/app/cobalt/lib/libcobalt.so").unwrap();
    let content_dir = CString::new("/app/cobalt/content").unwrap();
    let font_dir = CString::new("/app/cobalt/fonts/font_files").unwrap();
    let font_cfg_dir = CString::new("/app/cobalt/fonts/config").unwrap();
    let cache_dir = CString::new("/cache/cobalt").unwrap();
    let storage_dir = CString::new("/data/cobalt").unwrap();
    let url_c = CString::new(query_link(&initial_url)).unwrap();
    let render_node_c = render_node.as_deref().map(|s| CString::new(s).unwrap());

    let cfg = CobaltConfig {
        lib_path: lib_path.as_ptr(),
        content_dir: content_dir.as_ptr(),
        font_dir: font_dir.as_ptr(),
        font_cfg_dir: font_cfg_dir.as_ptr(),
        cache_dir: cache_dir.as_ptr(),
        storage_dir: storage_dir.as_ptr(),
        url: url_c.as_ptr(),
        render_node: render_node_c
            .as_ref()
            .map_or(std::ptr::null(), |c| c.as_ptr()),
        width: render_w,
        height: render_h,
        video_pixel_ratio: video_ratio,
        pi3,
        video_max_width: caps.max_width,
        video_max_height: caps.max_height,
        video_max_fps: caps.max_fps,
        video_codecs: caps.codecs,
        wake,
        on_frame: software.then_some(on_cobalt_frame),
        on_dmabuf: (!software).then_some(on_cobalt_dmabuf),
        on_stream: Some(on_cobalt_stream),
        on_bounds,
        on_offline,
        on_speed,
        user_data: cb_ptr as *mut c_void,
    };

    if !unsafe { matte_cobalt_start(&cfg) } {
        return launch_error(
            &app,
            "Cobalt couldn’t start. Restart Matte and try again.",
            "Evergreen initialization failed",
        );
    }
    let mut ready = false;
    let (mut visible, mut suspended) = (true, false);
    follow_player(&app);

    let (mut free, mut frame_due) = (true, true);
    let mut told_offline: Option<Instant> = None;
    let mut told_speed = false;

    'run: loop {
        if TERM.load(Ordering::Acquire) {
            break;
        }
        if unsafe { matte_cobalt_stop_requested() } {
            let _ = app.request_quit();
            break;
        }

        let mut deadline =
            Instant::now() + Duration::from_micros(unsafe { matte_cobalt_dispatch() });

        let cmds = std::mem::take(&mut frame_buf.lock().unwrap().stream);
        for cmd in cmds {
            run_stream(&app, cmd);
        }

        // YouTube's menu shows the speed asked for: say once that it isn't so.
        if !told_speed && OTHER_SPEED.swap(false, atomic::Ordering::Acquire) {
            told_speed = true;
            if let Err(e) = app.notify(NORMAL_SPEED, matte_sdk::Tone::Info, false) {
                eprintln!("[matte-cobalt] notification failed: {e:?}");
            }
        }

        // Each new try may fail too: a reminder now and then is enough.
        if PAGE_FAILED.swap(false, atomic::Ordering::Acquire)
            && told_offline.is_none_or(|at| at.elapsed() >= Duration::from_secs(60))
        {
            let first = told_offline.replace(Instant::now()).is_none();
            if let Err(e) = app.notify(OFFLINE, matte_sdk::Tone::Warning, first) {
                eprintln!("[matte-cobalt] notification failed: {e:?}");
            }
        }

        if let Some(ref mut gs) = gpu_surface {
            let pending = frame_buf.lock().unwrap().pending_dmabuf.take();
            if let Some(mut p) = pending {
                let i = p.buffer_index;
                if !frame_buf.lock().unwrap().attached[i] {
                    let fd = unsafe { BorrowedFd::borrow_raw(p.dmabuf_fd) };
                    if let Err(e) = gs.attach_dmabuf(
                        i,
                        &[fd],
                        p.width,
                        p.height,
                        p.fourcc,
                        p.modifier,
                        &[p.offset],
                        &[p.pitch],
                    ) {
                        eprintln!("[render] attach slot {i}: {e:?}");
                        continue;
                    }
                    frame_buf.lock().unwrap().attached[i] = true;
                }
                apply_bounds(&app, frame_buf);
                if let Err(e) = gs.commit(i, &[]) {
                    eprintln!("[render] commit slot {i}: {e:?}");
                    frame_buf.lock().unwrap().attached[i] = false;
                    continue;
                }
                p.submitted = true;
                if let Some(stats) = stats.as_mut() {
                    stats.committed(p.rendered, frame_buf.lock().unwrap().superseded);
                }
                if !ready {
                    ready = app.ready().is_ok();
                }
            }
        } else if let Some(ref mut cs) = cpu_surface {
            if free && frame_due {
                let mut guard = frame_buf.lock().unwrap();
                if guard.dirty && guard.width == render_w && guard.height == render_h {
                    let dst = cs.buffer_mut(0);
                    let len = dst.len().min(guard.rgba.len());
                    dst[..len].copy_from_slice(&guard.rgba[..len]);
                    guard.dirty = false;
                    drop(guard);

                    apply_bounds(&app, frame_buf);
                    if let Err(e) = cs.commit(0, &[]) {
                        eprintln!("[render] CPU commit: {e:?}");
                        continue;
                    }
                    if !ready {
                        ready = app.ready().is_ok();
                    }
                    free = false;
                    frame_due = false;
                }
            }
        }

        if let Some(due) = bounds_due(frame_buf) {
            if due <= Instant::now() {
                apply_bounds(&app, frame_buf);
            } else {
                deadline = deadline.min(due);
            }
        }

        let mut next =
            match app.next_event_timeout(deadline.saturating_duration_since(Instant::now())) {
                Ok(ev) => Some(ev),
                Err(RecvTimeoutError::Timeout) => None,
                Err(RecvTimeoutError::Disconnected) => break,
            };
        while let Some(ev) = next {
            match ev {
                Event::Frame => {
                    frame_due = true;
                    if gpu_surface.is_some() {
                        unsafe { matte_cobalt_on_vsync() };
                    }
                }
                Event::Released(idx) => {
                    free = true;
                    if gpu_surface.is_some() {
                        unsafe { matte_cobalt_release_buffer(idx as c_int) };
                    }
                }
                Event::Visible(_) | Event::Suspend | Event::Resume => {
                    match ev {
                        Event::Visible(v) => visible = v,
                        Event::Suspend => suspended = true,
                        _ => suspended = false,
                    }
                    if let Some(stats) = stats.as_mut() {
                        stats.last = None;
                        stats.input = None;
                    }
                    unsafe { matte_cobalt_visibility(visible, suspended) };
                }
                Event::Resize(w, h) if w > 0 && h > 0 => {
                    pending_ratio = Some(output_ratio(w, h));
                }
                Event::Open(Intent::Launch) => {}
                Event::Open(Intent::Uri(uri)) => {
                    let uri = canonical_origin(uri);
                    if launch_uri(&uri) {
                        pending_link = CString::new(uri).ok();
                    }
                }
                Event::Action(name) if visible && !suspended => {
                    if let Some(key) = map_action(&name) {
                        if let Some(stats) = stats.as_mut() {
                            stats.input = Some(Instant::now());
                        }
                        unsafe { matte_cobalt_send_key(key) };
                        // Let Evergreen process focus changes before the next
                        // queued action, even during a burst of remote repeats.
                        break;
                    }
                }
                Event::Closed | Event::Stop => {
                    break 'run;
                }
                _ => {}
            }
            // Frozen engines must receive Unfreeze before any other event.
            if visible && !suspended {
                if let Some(ratio) = pending_ratio.take() {
                    unsafe { matte_cobalt_video_ratio(ratio) };
                }
                if let Some(uri) = pending_link.take() {
                    let uri = CString::new(query_link(&uri.to_string_lossy())).unwrap();
                    unsafe { matte_cobalt_link(uri.as_ptr()) };
                }
            }
            next = app.try_next_event();
        }
    }

    unsafe {
        matte_cobalt_stop();
    }
    let cmds = std::mem::take(&mut frame_buf.lock().unwrap().stream);
    if cmds.iter().any(|c| matches!(c, StreamCmd::Close)) {
        let _ = app.close_stream();
    }
}
