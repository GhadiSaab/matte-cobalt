use matte_sdk::{App, Event, Rect};
use std::ffi::{c_char, c_int, c_void, CString};
use std::os::fd::BorrowedFd;
use std::sync::mpsc::RecvTimeoutError;
use std::sync::{Arc, Mutex};
use std::time::Duration;

const SB_KEY_RETURN: c_int = 0x0D;
const SB_KEY_ESCAPE: c_int = 0x1B;
const SB_KEY_LEFT: c_int = 0x25;
const SB_KEY_UP: c_int = 0x26;
const SB_KEY_RIGHT: c_int = 0x27;
const SB_KEY_DOWN: c_int = 0x28;
const SB_KEY_MEDIA_PLAY_PAUSE: c_int = 0xB3;
const SB_KEY_MEDIA_NEXT: c_int = 0xB0;
const SB_KEY_MEDIA_PREV: c_int = 0xB1;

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
    on_frame: Option<CobaltFrameCallback>,
    on_dmabuf: Option<CobaltDmabufCallback>,
    user_data: *mut c_void,
}

extern "C" {
    fn matte_cobalt_start(cfg: *const CobaltConfig) -> bool;
    fn matte_cobalt_pump_ms(duration_ms: c_int);
    fn matte_cobalt_send_key(sb_key: c_int);
    fn matte_cobalt_release_buffer(buffer_index: c_int);
    fn matte_cobalt_on_vsync();
    fn matte_cobalt_stop();
    fn matte_cobalt_stop_requested() -> bool;
}

struct PendingDmabuf {
    buffer_index: usize,
    dmabuf_fd: c_int,
    width: u32,
    height: u32,
    fourcc: u32,
    modifier: u64,
    offset: u32,
    pitch: u32,
    is_new: bool,
}

struct FrameBuf {
    rgba: Vec<u8>,
    width: u32,
    height: u32,
    dirty: bool,
    pending_dmabuf: Option<PendingDmabuf>,
}

extern "C" fn on_cobalt_frame(
    user_data: *mut c_void,
    rgba: *const u8,
    width: u32,
    height: u32,
) {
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
    guard.rgba.copy_from_slice(src);
    guard.width = width;
    guard.height = height;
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
    guard.pending_dmabuf = Some(PendingDmabuf {
        buffer_index: buffer_index as usize,
        dmabuf_fd,
        width,
        height,
        fourcc,
        modifier,
        offset,
        pitch,
        is_new,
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
        "fast_forward" | "fast-forward" => Some(SB_KEY_MEDIA_NEXT),
        "rewind" => Some(SB_KEY_MEDIA_PREV),
        _ => None,
    }
}

fn main() {
    let app = App::connect().expect("failed to connect to Matte system APIs");

    let mut initial_url = String::from("https://www.youtube.com/tv");
    let (w, h) = loop {
        match app.next_event() {
            Some(Event::Resize(w, h)) => break (w, h),
            Some(Event::Open(Some(uri))) if !uri.is_empty() => initial_url = uri,
            Some(Event::Closed | Event::Stop) | None => return,
            _ => {}
        }
    };

    let render_w = w.min(3840);
    let render_h = h.min(2160);

    let render_node = app.render_node().ok().flatten();
    eprintln!("[matte-cobalt] render_node = {:?}", render_node);

    let mut gpu_surface = if render_node.is_some() {
        app.create_gpu_surface(render_w, render_h).ok()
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

    let frame_buf = Arc::new(Mutex::new(FrameBuf {
        rgba: Vec::new(),
        width: render_w,
        height: render_h,
        dirty: false,
        pending_dmabuf: None,
    }));
    let cb_ptr = Arc::into_raw(Arc::clone(&frame_buf));

    let lib_path = CString::new("/app/cobalt/lib/libcobalt.so").unwrap();
    let content_dir = CString::new("/app/cobalt/content").unwrap();
    let font_dir = CString::new("/app/cobalt/fonts/font_files").unwrap();
    let font_cfg_dir = CString::new("/app/cobalt/fonts/config").unwrap();
    let cache_dir = CString::new("/cache/cobalt").unwrap();
    let storage_dir = CString::new("/data/cobalt").unwrap();
    let url_c = CString::new(initial_url.as_str()).unwrap();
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
        on_frame: Some(on_cobalt_frame),
        on_dmabuf: Some(on_cobalt_dmabuf),
        user_data: cb_ptr as *mut c_void,
    };

    if !unsafe { matte_cobalt_start(&cfg) } {
        eprintln!("[matte-cobalt] failed to start Cobalt Evergreen");
        return;
    }
    let _ = app.ready();

    let (mut free, mut frame_due) = (true, true);

    loop {
        if unsafe { matte_cobalt_stop_requested() } {
            let _ = app.request_quit();
            break;
        }

        unsafe { matte_cobalt_pump_ms(4) };

        if let Some(ref mut gs) = gpu_surface {
            let pending = frame_buf.lock().unwrap().pending_dmabuf.take();
            if let Some(p) = pending {
                if p.is_new {
                    let fd = unsafe { BorrowedFd::borrow_raw(p.dmabuf_fd) };
                    let _ = gs.attach_dmabuf(
                        p.buffer_index,
                        &[fd],
                        p.width,
                        p.height,
                        p.fourcc,
                        p.modifier,
                        &[p.offset],
                        &[p.pitch],
                    );
                }
                let _ = gs.commit(
                    p.buffer_index,
                    &[Rect {
                        x: 0,
                        y: 0,
                        w: p.width as i64,
                        h: p.height as i64,
                    }],
                );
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

                    let _ = cs.commit(
                        0,
                        &[Rect {
                            x: 0,
                            y: 0,
                            w: render_w as i64,
                            h: render_h as i64,
                        }],
                    );
                    free = false;
                    frame_due = false;
                }
            }
        }

        let mut next = match app.next_event_timeout(Duration::from_millis(4)) {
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
                Event::Action(name) => {
                    if let Some(key) = map_action(&name) {
                        unsafe { matte_cobalt_send_key(key) };
                    }
                }
                Event::Closed | Event::Stop => {
                    unsafe { matte_cobalt_stop() };
                    return;
                }
                _ => {}
            }
            next = app.try_next_event();
        }
    }

    unsafe {
        matte_cobalt_stop();
        drop(Arc::from_raw(cb_ptr));
    }
}
