use crate::image::Image;
use kbit_core::{FONT_H, PixFmt, font};
use std::f64::consts::PI;

const MIN_SCALE: f64 = 0.01;
const MAX_SCALE: f64 = 100.0;

#[derive(Clone, Copy, Debug, PartialEq, Eq, Default)]
pub enum Scaling {
    None = 0,
    Shrink = 1,
    #[default]
    Full = 2,
    Crop = 3,
}

impl Scaling {
    pub fn next(self) -> Self {
        match self {
            Self::None => Self::Shrink,
            Self::Shrink => Self::Full,
            Self::Full => Self::Crop,
            Self::Crop => Self::None,
        }
    }

    pub fn name(self) -> &'static str {
        match self {
            Self::None => "none",
            Self::Shrink => "shrink",
            Self::Full => "full",
            Self::Crop => "crop",
        }
    }
}

#[derive(Clone, Copy, Debug, PartialEq, Eq, Default)]
pub enum Upscaling {
    #[default]
    Linear = 0,
    Nearest = 1,
}

impl Upscaling {
    pub fn next(self) -> Self {
        match self {
            Self::Linear => Self::Nearest,
            Self::Nearest => Self::Linear,
        }
    }

    pub fn name(self) -> &'static str {
        match self {
            Self::Linear => "linear",
            Self::Nearest => "nearest_neighbour",
        }
    }
}

#[derive(Clone, Copy, Debug)]
pub struct View {
    pub scale: f64,
    pub pan_x: f64,
    pub pan_y: f64,
    pub rotation: f64,
    pub flip_h: bool,
    pub flip_v: bool,
    pub bg_checks: bool,
    pub scaling: Scaling,
    pub upscaling: Upscaling,
    pub bg_rgb: u32,
    pub init_pan_x: f64,
    pub init_pan_y: f64,
}

impl Default for View {
    fn default() -> Self {
        Self {
            scale: 1.0,
            pan_x: 0.0,
            pan_y: 0.0,
            rotation: 0.0,
            flip_h: false,
            flip_v: false,
            bg_checks: false,
            scaling: Scaling::Full,
            upscaling: Upscaling::Linear,
            bg_rgb: 0,
            init_pan_x: 0.5,
            init_pan_y: 0.5,
        }
    }
}

#[derive(Clone, Copy, Debug)]
pub struct OverlayStyle {
    pub visible: bool,
    pub position_bottom: bool,
    pub text_rgb: u32,
    pub bg_rgb: u32,
    pub text_alpha: u8,
    pub bg_alpha: u8,
    pub font_scale: i32,
}

impl Default for OverlayStyle {
    fn default() -> Self {
        Self {
            visible: false,
            position_bottom: false,
            text_rgb: 0x00FF_FFFF,
            bg_rgb: 0x0000_0000,
            text_alpha: 0xFF,
            bg_alpha: 0xC3,
            font_scale: 1,
        }
    }
}

#[derive(Clone, Copy, Debug, Default)]
pub struct Viewport {
    pub visible: bool,
    pub needs_cpu: bool,
    pub wl_transform: i32,
    pub dst_x: i32,
    pub dst_y: i32,
    pub dst_w: i32,
    pub dst_h: i32,
    pub src_x: f64,
    pub src_y: f64,
    pub src_w: f64,
    pub src_h: f64,
}

#[inline(always)]
fn clampd(x: f64, lo: f64, hi: f64) -> f64 {
    if !x.is_finite() || x < lo {
        lo
    } else if x > hi {
        hi
    } else {
        x
    }
}

fn compose_transform(v: &View, img: Option<&Image>) -> (f64, bool) {
    let eff = (if v.rotation.is_finite() {
        v.rotation
    } else {
        0.0
    }) + if v.flip_v { 180.0 } else { 0.0 };
    let uf = v.flip_h ^ v.flip_v;
    let exif_rot = img.map_or(0, |i| i.exif_rot) as f64;
    let exif_flip = img.is_some_and(|i| i.exif_flip_h);
    let deg = eff + if uf { -exif_rot } else { exif_rot };
    (deg, uf ^ exif_flip)
}

fn rotated_dims(v: &View, img: &Image) -> (f64, f64) {
    let (deg, _) = compose_transform(v, Some(img));
    let rad = (deg % 360.0) * (PI / 180.0);
    let c = rad.cos().abs();
    let s = rad.sin().abs();
    let ow = (img.orig_w as f64) * c + (img.orig_h as f64) * s;
    let oh = (img.orig_w as f64) * s + (img.orig_h as f64) * c;
    (ow, oh)
}

impl View {
    pub fn center(&mut self) {
        self.pan_x = 0.0;
        self.pan_y = 0.0;
    }

    pub fn reset(&mut self, img: Option<&Image>, win_w: i32, win_h: i32) {
        if !self.rotation.is_finite() {
            self.rotation = 0.0;
        }
        let Some(img) = img else {
            self.scale = 1.0;
            self.pan_x = 0.0;
            self.pan_y = 0.0;
            return;
        };
        if img.orig_w <= 0 || img.orig_h <= 0 || win_w <= 0 || win_h <= 0 {
            self.scale = 1.0;
            self.pan_x = 0.0;
            self.pan_y = 0.0;
            return;
        }
        let (rw, rh) = rotated_dims(self, img);
        let sx = (win_w as f64) / rw;
        let sy = (win_h as f64) / rh;
        let sc = match self.scaling {
            Scaling::None => 1.0,
            Scaling::Shrink => 1.0_f64.min(sx.min(sy)),
            Scaling::Crop => sx.max(sy),
            Scaling::Full => sx.min(sy),
        };
        self.scale = clampd(sc, MIN_SCALE, MAX_SCALE);
        let ipx = if self.init_pan_x.is_finite() {
            clampd(self.init_pan_x, 0.0, 1.0)
        } else {
            0.5
        };
        let ipy = if self.init_pan_y.is_finite() {
            clampd(self.init_pan_y, 0.0, 1.0)
        } else {
            0.5
        };
        self.pan_x = (0.5 - ipx) * (rw * self.scale - (win_w as f64)).max(0.0);
        self.pan_y = (0.5 - ipy) * (rh * self.scale - (win_h as f64)).max(0.0);
    }

    pub fn zoom(&mut self, steps: f64, win_w: i32, win_h: i32, px: f64, py: f64) {
        if !steps.is_finite() {
            return;
        }
        let os = if self.scale.is_finite() && self.scale > 0.0 {
            clampd(self.scale, MIN_SCALE, MAX_SCALE)
        } else {
            1.0
        };
        if !self.pan_x.is_finite() {
            self.pan_x = 0.0;
        }
        if !self.pan_y.is_finite() {
            self.pan_y = 0.0;
        }
        let ns = clampd(os * 1.25_f64.powf(steps), MIN_SCALE, MAX_SCALE);
        let ratio = ns / os;
        let hw = (win_w as f64) * 0.5;
        let hh = (win_h as f64) * 0.5;
        let rx = (if px.is_finite() { px } else { hw }) - hw;
        let ry = (if py.is_finite() { py } else { hh }) - hh;
        self.pan_x = rx - (rx - self.pan_x) * ratio;
        self.pan_y = ry - (ry - self.pan_y) * ratio;
        self.scale = ns;
    }

    pub fn pan(&mut self, dx: f64, dy: f64) {
        if !self.pan_x.is_finite() {
            self.pan_x = 0.0;
        }
        if !self.pan_y.is_finite() {
            self.pan_y = 0.0;
        }
        if dx.is_finite() {
            self.pan_x += dx;
        }
        if dy.is_finite() {
            self.pan_y += dy;
        }
    }

    pub fn clamp_pan(&mut self, img: Option<&Image>, win_w: i32, win_h: i32) {
        if !self.pan_x.is_finite() {
            self.pan_x = 0.0;
        }
        if !self.pan_y.is_finite() {
            self.pan_y = 0.0;
        }
        self.scale = clampd(self.scale, MIN_SCALE, MAX_SCALE);
        let Some(img) = img else {
            return;
        };
        if img.orig_w <= 0 || img.orig_h <= 0 {
            return;
        }
        let (rw, rh) = rotated_dims(self, img);
        let dw = rw * self.scale;
        let dh = rh * self.scale;
        let mx = (((win_w as f64) + dw) * 0.5 - 16.0_f64.min(dw * 0.5)).max(0.0);
        let my = (((win_h as f64) + dh) * 0.5 - 16.0_f64.min(dh * 0.5)).max(0.0);
        self.pan_x = clampd(self.pan_x, -mx, mx);
        self.pan_y = clampd(self.pan_y, -my, my);
    }

    pub fn needs_fullres(&self, img: Option<&Image>) -> bool {
        let Some(img) = img else {
            return false;
        };
        img.is_downscaled
            && img.w > 0
            && self.scale.is_finite()
            && (self.scale * (img.orig_w as f64)) > ((img.w as f64) * 1.05)
    }

    pub fn wl_transform(&self, img: Option<&Image>) -> Option<i32> {
        let (deg, fl) = compose_transform(self, img);
        let mut d = deg % 360.0;
        if d < 0.0 {
            d += 360.0;
        }
        let q = (d / 90.0).round() as i64;
        if (d - (q as f64) * 90.0).abs() > 1e-4 {
            return None;
        }
        const LUT: [[i32; 4]; 2] = [[0, 1, 2, 3], [4, 7, 6, 5]];
        Some(LUT[usize::from(fl)][(q.rem_euclid(4)) as usize])
    }

    pub fn calc_viewport(
        &self,
        img: Option<&Image>,
        log_w: i32,
        log_h: i32,
        scale_120: i32,
    ) -> Viewport {
        let Some(img) = img else {
            return Viewport::default();
        };
        if img.w <= 0
            || img.h <= 0
            || img.orig_w <= 0
            || img.orig_h <= 0
            || log_w <= 0
            || log_h <= 0
            || !self.scale.is_finite()
            || self.scale <= 0.0
            || !self.pan_x.is_finite()
            || !self.pan_y.is_finite()
        {
            return Viewport::default();
        }
        let Some(t) = self.wl_transform(Some(img)) else {
            return Viewport {
                visible: true,
                needs_cpu: true,
                ..Viewport::default()
            };
        };
        if self.upscaling == Upscaling::Nearest
            && self.scale * ((img.orig_w as f64) / (img.w as f64)) > 1.0
        {
            return Viewport {
                visible: true,
                needs_cpu: true,
                ..Viewport::default()
            };
        }

        let swap = (t & 1) != 0;
        let (tw, th) = if swap { (img.h, img.w) } else { (img.w, img.h) };
        let inv = 120.0 / (if scale_120 > 0 { scale_120 } else { 120 }) as f64;
        let dw = (if swap { img.orig_h } else { img.orig_w } as f64) * self.scale * inv;
        let dh = (if swap { img.orig_w } else { img.orig_h } as f64) * self.scale * inv;
        let left = (log_w as f64) * 0.5 + self.pan_x * inv - dw * 0.5;
        let top = (log_h as f64) * 0.5 + self.pan_y * inv - dh * 0.5;
        let dx0 = clampd(left.max(0.0).floor(), 0.0, log_w as f64) as i32;
        let dy0 = clampd(top.max(0.0).floor(), 0.0, log_h as f64) as i32;
        let dx1 = clampd((left + dw).min(log_w as f64).ceil(), 0.0, log_w as f64) as i32;
        let dy1 = clampd((top + dh).min(log_h as f64).ceil(), 0.0, log_h as f64) as i32;
        if dx1 <= dx0 || dy1 <= dy0 {
            return Viewport::default();
        }

        let mut sx0 = ((dx0 as f64) - left) * ((tw as f64) / dw);
        let mut sx1 = ((dx1 as f64) - left) * ((tw as f64) / dw);
        let mut sy0 = ((dy0 as f64) - top) * ((th as f64) / dh);
        let mut sy1 = ((dy1 as f64) - top) * ((th as f64) / dh);
        clamp_src_span(&mut sx0, &mut sx1, tw as f64);
        clamp_src_span(&mut sy0, &mut sy1, th as f64);
        Viewport {
            visible: true,
            needs_cpu: false,
            wl_transform: t,
            dst_x: dx0,
            dst_y: dy0,
            dst_w: dx1 - dx0,
            dst_h: dy1 - dy0,
            src_x: sx0,
            src_y: sy0,
            src_w: sx1 - sx0,
            src_h: sy1 - sy0,
        }
    }
}

fn clamp_src_span(s0: &mut f64, s1: &mut f64, max_s: f64) {
    const EPS: f64 = 1.0 / 256.0;
    *s0 = clampd(*s0, 0.0, max_s);
    *s1 = clampd(*s1, 0.0, max_s);
    if *s1 - *s0 < EPS {
        if *s0 + EPS <= max_s {
            *s1 = *s0 + EPS;
        } else {
            *s1 = max_s;
            *s0 = (max_s - EPS).max(0.0);
        }
    }
}

#[inline(always)]
fn blend_premul(dst: u32, b: u32, g: u32, r: u32, a: u32) -> u32 {
    if a == 255 {
        return 0xFF00_0000 | (r << 16) | (g << 8) | b;
    }
    if a == 0 {
        return dst;
    }
    let inv = 255 - a;
    let dr = ((dst >> 16) & 255) * inv;
    let dg = ((dst >> 8) & 255) * inv;
    let db = (dst & 255) * inv;
    let or = (r + ((dr + 1 + (dr >> 8)) >> 8)).min(255);
    let og = (g + ((dg + 1 + (dg >> 8)) >> 8)).min(255);
    let ob = (b + ((db + 1 + (db >> 8)) >> 8)).min(255);
    0xFF00_0000 | (or << 16) | (og << 8) | ob
}

#[allow(clippy::too_many_arguments)]
pub fn render_frame(
    dst: &mut [u32],
    dst_w: i32,
    dst_h: i32,
    img: Option<&Image>,
    view: &View,
    ov: Option<&OverlayStyle>,
    overlay_text: Option<&str>,
    cmd_active: bool,
    cmd_text: Option<&str>,
    cmd_cursor: i32,
) {
    if dst_w <= 0 || dst_h <= 0 {
        return;
    }
    let (dw, dh) = (dst_w as usize, dst_h as usize);
    let Some(total) = dw.checked_mul(dh) else {
        return;
    };
    if dst.len() < total {
        return;
    }
    let dst = &mut dst[..total];

    let bg = 0xFF00_0000 | (view.bg_rgb & 0x00FF_FFFF);
    if !view.bg_checks {
        dst.fill(bg);
    } else {
        for y in 0..dh {
            let row = &mut dst[y * dw..(y + 1) * dw];
            let yb = (y >> 4) & 1;
            for (x, p) in row.iter_mut().enumerate() {
                *p = if (((x >> 4) & 1) ^ yb) != 0 {
                    0xFFC0_C0C0
                } else {
                    0xFF80_8080
                };
            }
        }
    }

    if let Some(img) = img
        && img.w > 0
        && img.h > 0
        && img.orig_w > 0
        && img.orig_h > 0
        && view.scale.is_finite()
        && view.scale > 0.0
        && view.pan_x.is_finite()
        && view.pan_y.is_finite()
    {
        let src_u32 = img.pixels_u32();
        let sw = img.w as usize;
        let sh = img.h as usize;
        if src_u32.len() >= sw.saturating_mul(sh) {
            let (deg, flip_h) = compose_transform(view, Some(img));
            let rad = (deg % 360.0) * (PI / 180.0);
            let mut ca = rad.cos();
            let mut sa = rad.sin();
            if ca.abs() < 1e-9 {
                ca = 0.0;
            }
            if sa.abs() < 1e-9 {
                sa = 0.0;
            }
            let sc = clampd(view.scale, MIN_SCALE, MAX_SCALE);
            let cx = (dst_w as f64) * 0.5 + view.pan_x;
            let cy = (dst_h as f64) * 0.5 + view.pan_y;
            let hw = (img.orig_w as f64) * sc * 0.5;
            let hh = (img.orig_h as f64) * sc * 0.5;
            let bx = hw * ca.abs() + hh * sa.abs();
            let by = hw * sa.abs() + hh * ca.abs();
            let x0 = clampd((cx - bx).floor(), 0.0, dst_w as f64) as usize;
            let x1 = clampd((cx + bx).ceil(), 0.0, dst_w as f64) as usize;
            let y0 = clampd((cy - by).floor(), 0.0, dst_h as f64) as usize;
            let y1 = clampd((cy + by).ceil(), 0.0, dst_h as f64) as usize;

            let isx = ((img.w as f64) / (img.orig_w as f64)) / sc
                * if flip_h { -1.0 } else { 1.0 };
            let isy = ((img.h as f64) / (img.orig_h as f64)) / sc;
            let a11 = ca * isx;
            let a12 = sa * isx;
            let a21 = -sa * isy;
            let a22 = ca * isy;
            let du = (a11 * 65536.0).round() as i64;
            let dv = (a21 * 65536.0).round() as i64;
            let sw1 = (sw - 1) as i32;
            let sh1 = (sh - 1) as i32;
            let mu = (sw as u64) << 16;
            let mv = (sh as u64) << 16;
            let near = view.upscaling == Upscaling::Nearest
                && sc * ((img.orig_w as f64) / (img.w as f64)) >= 1.0;
            let alpha = img.fmt == PixFmt::Argb8888;

            if x0 < x1 && y0 < y1 {
                for sy in y0..y1 {
                    let dy = (sy as f64) + 0.5 - cy;
                    let dx0 = (x0 as f64) + 0.5 - cx;
                    let mut u = ((dx0 * a11 + dy * a12 + (sw as f64) * 0.5) * 65536.0).round() as i64;
                    let mut v = ((dx0 * a21 + dy * a22 + (sh as f64) * 0.5) * 65536.0).round() as i64;
                    let row = &mut dst[sy * dw..(sy + 1) * dw];
                    for slot in &mut row[x0..x1] {
                        if (u as u64) < mu && (v as u64) < mv {
                            if near {
                                let p = src_u32[((v >> 16) as usize) * sw + ((u >> 16) as usize)];
                                let [b, g, r, a] = p.to_le_bytes();
                                *slot = if alpha {
                                    blend_premul(*slot, b as u32, g as u32, r as u32, a as u32)
                                } else {
                                    0xFF00_0000 | ((r as u32) << 16) | ((g as u32) << 8) | (b as u32)
                                };
                            } else {
                                let su = u - 32768;
                                let sv = v - 32768;
                                let mut xi = (su >> 16) as i32;
                                let mut yi = (sv >> 16) as i32;
                                let mut fx = ((su >> 8) & 255) as u32;
                                let mut fy = ((sv >> 8) & 255) as u32;
                                if xi < 0 {
                                    xi = 0;
                                    fx = 0;
                                } else if xi >= sw1 {
                                    xi = sw1;
                                    fx = 0;
                                }
                                if yi < 0 {
                                    yi = 0;
                                    fy = 0;
                                } else if yi >= sh1 {
                                    yi = sh1;
                                    fy = 0;
                                }
                                let xi1 = (xi + 1).min(sw1) as usize;
                                let yi1 = (yi + 1).min(sh1) as usize;
                                let r0 = (yi as usize) * sw;
                                let r1 = yi1 * sw;
                                let p00 = src_u32[r0 + (xi as usize)].to_le_bytes();
                                let p10 = src_u32[r0 + xi1].to_le_bytes();
                                let p01 = src_u32[r1 + (xi as usize)].to_le_bytes();
                                let p11 = src_u32[r1 + xi1].to_le_bytes();
                                let w00 = (256 - fx) * (256 - fy);
                                let w10 = fx * (256 - fy);
                                let w01 = (256 - fx) * fy;
                                let w11 = fx * fy;
                                let b = (p00[0] as u32 * w00
                                    + p10[0] as u32 * w10
                                    + p01[0] as u32 * w01
                                    + p11[0] as u32 * w11)
                                    >> 16;
                                let g = (p00[1] as u32 * w00
                                    + p10[1] as u32 * w10
                                    + p01[1] as u32 * w01
                                    + p11[1] as u32 * w11)
                                    >> 16;
                                let r = (p00[2] as u32 * w00
                                    + p10[2] as u32 * w10
                                    + p01[2] as u32 * w01
                                    + p11[2] as u32 * w11)
                                    >> 16;
                                if alpha {
                                    let a = (p00[3] as u32 * w00
                                        + p10[3] as u32 * w10
                                        + p01[3] as u32 * w01
                                        + p11[3] as u32 * w11)
                                        >> 16;
                                    *slot = blend_premul(*slot, b, g, r, a);
                                } else {
                                    *slot = 0xFF00_0000 | (r << 16) | (g << 8) | b;
                                }
                            }
                        }
                        u = u.wrapping_add(du);
                        v = v.wrapping_add(dv);
                    }
                }
            }
        }
    }

    let fs = ov.map_or(1, |o| o.font_scale.clamp(1, 16));
    let bh = FONT_H * fs + 8 * fs;
    if let (Some(ov), Some(txt)) = (ov, overlay_text)
        && ov.visible
        && !txt.is_empty()
    {
        let y_top = if ov.position_bottom {
            dst_h - bh - if cmd_active { bh } else { 0 }
        } else {
            0
        };
        font::draw_bar(
            dst,
            dst_w,
            dst_h,
            y_top,
            fs,
            txt,
            -1,
            ov.text_rgb,
            ov.text_alpha,
            ov.bg_rgb,
            ov.bg_alpha,
        );
    }
    if cmd_active
        && let Some(txt) = cmd_text
    {
        font::draw_bar(
            dst,
            dst_w,
            dst_h,
            dst_h - bh,
            fs,
            txt,
            cmd_cursor,
            0x00FF_FFFF,
            0xFF,
            0x0000_0000,
            0xE0,
        );
    }
}
