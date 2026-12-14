use matte_sdk::Rect;
use std::time::Instant;

pub fn size(w: u32, h: u32, profile: &str) -> (u32, u32) {
    let (mw, mh) = match profile {
        "720p" => (1280, 720),
        "native" => (3840, 2160),
        _ => (1920, 1080),
    };
    let scale = (mw as f64 / w as f64).min(mh as f64 / h as f64).min(1.);
    (
        ((w as f64 * scale).round() as u32).max(1),
        ((h as f64 * scale).round() as u32).max(1),
    )
}

#[derive(Default)]
pub struct Stats {
    pub last: Option<Instant>,
    pub input: Option<Instant>,
    frames: u64,
    gaps: u64,
    max_ms: f64,
}

impl Stats {
    pub fn committed(&mut self, rendered: Instant, dropped: u64) {
        let now = Instant::now();
        if self.input.is_some_and(|t| t <= rendered) {
            let latency = now.duration_since(self.input.take().unwrap());
            eprintln!(
                "[render] input to next commit {:.2} ms",
                latency.as_secs_f64() * 1000.
            );
        }
        if let Some(last) = self.last.replace(now) {
            let ms = now.duration_since(last).as_secs_f64() * 1000.;
            self.max_ms = self.max_ms.max(ms);
            self.gaps += u64::from(ms > 20.);
        }
        self.frames += 1;
        if self.frames == 120 {
            eprintln!("[render] 120 commits, max interval {:.2} ms, {} gaps over 20 ms, {} superseded since launch",self.max_ms,self.gaps,dropped);
            self.frames = 0;
            self.gaps = 0;
            self.max_ms = 0.;
        }
    }
}

pub fn bounds((sw, sh): (u32, u32), (x, y, w, h): (i32, i32, i32, i32)) -> Option<Rect> {
    if (w, h) == (0, 0) {
        return Some(Rect {
            x: 0,
            y: 0,
            w: 10000,
            h: 10000,
        });
    }
    let axis = |pos: i32, len: i32, size: u32| {
        let size = i64::from(size.max(1));
        let scaled = |v: i64| (v.clamp(0, size) * 10000 + size / 2) / size;
        let start = scaled(i64::from(pos));
        let end = scaled(i64::from(pos) + i64::from(len));
        (end > start).then_some((start, end - start))
    };
    let (x, w) = axis(x, w, sw)?;
    let (y, h) = axis(y, h, sh)?;
    Some(Rect { x, y, w, h })
}

#[test]
fn bounds_clip_and_scale() {
    let stage = (1920, 1080);
    assert_eq!(
        bounds(stage, (960, 0, 960, 540)),
        Some(Rect {
            x: 5000,
            y: 0,
            w: 5000,
            h: 5000
        })
    );
    assert_eq!(
        bounds(stage, (-10, 0, i32::MAX, 1080)),
        bounds(stage, (0, 0, 0, 0))
    );
    assert_eq!(bounds(stage, (1930, 0, 1, 1)), None);
}
#[cfg(test)]
mod tests {
    use super::*;
    #[test]
    fn scale_only_the_ui() {
        assert_eq!(size(3840, 2160, "1080p"), (1920, 1080));
        assert_eq!(size(3840, 2160, "720p"), (1280, 720));
        assert_eq!(size(3840, 2160, "native"), (3840, 2160));
        assert_eq!(size(1280, 720, "native"), (1280, 720));
        assert_eq!(size(2560, 1080, "unknown"), (1920, 810));
        assert_eq!(size(1024, 768, "720p"), (960, 720));
    }
}
