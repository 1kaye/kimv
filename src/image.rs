use kbit::wl::ShmBuffer;
use kbit_core::PixFmt;
use kimv_codecs::{
    DecodedStatic, DecodedWebp, GifAnim, WebpAnim, alloc_shm_pixels, decode_gif, decode_jpeg,
    decode_png, decode_webp, premul_bgra_bytes, valid_dims,
};
use std::fs;
use std::os::fd::RawFd;
use std::path::Path;
use std::sync::atomic::{AtomicU64, Ordering};

static GEN_COUNTER: AtomicU64 = AtomicU64::new(1);

fn next_gen() -> u64 {
    GEN_COUNTER.fetch_add(1, Ordering::Relaxed)
}

enum ImageBacking {
    Shm(ShmBuffer),
    Gif(GifAnim),
    Webp(WebpAnim),
    Owned(Vec<u32>),
}

pub struct Image {
    backing: ImageBacking,
    pub gen_id: u64,
    pub w: i32,
    pub h: i32,
    pub orig_w: i32,
    pub orig_h: i32,
    pub fmt: PixFmt,
    pub exif_rot: i32,
    pub exif_flip_h: bool,
    pub is_downscaled: bool,
    pub is_animated: bool,
    pub playing: bool,
    pub frame_delay_ms: i32,
}

impl Image {
    pub fn from_pixels(pixels: Vec<u32>, w: i32, h: i32, fmt: PixFmt) -> Option<Self> {
        if w <= 0 || h <= 0 || pixels.len() < (w as usize).checked_mul(h as usize)? {
            return None;
        }
        Some(Self {
            backing: ImageBacking::Owned(pixels),
            gen_id: next_gen(),
            w,
            h,
            orig_w: w,
            orig_h: h,
            fmt,
            exif_rot: 0,
            exif_flip_h: false,
            is_downscaled: false,
            is_animated: false,
            playing: false,
            frame_delay_ms: 100,
        })
    }

    pub fn shm_fd(&self) -> RawFd {
        match &self.backing {
            ImageBacking::Shm(buf) => buf.fd(),
            _ => -1,
        }
    }

    pub fn shm_bytes(&self) -> usize {
        match &self.backing {
            ImageBacking::Shm(buf) => buf.byte_len(),
            _ => 0,
        }
    }

    pub fn pixels_u32(&self) -> &[u32] {
        match &self.backing {
            ImageBacking::Shm(buf) => buf.as_u32(),
            ImageBacking::Gif(anim) => anim.pixels(),
            ImageBacking::Webp(anim) => anim.pixels(),
            ImageBacking::Owned(v) => v,
        }
    }

    pub fn pixel_bgra(&self, idx: usize) -> [u8; 4] {
        self.pixels_u32()
            .get(idx)
            .copied()
            .unwrap_or(0)
            .to_le_bytes()
    }

    pub fn load(path: &Path, target_w: i32, target_h: i32) -> Option<Self> {
        let meta = fs::metadata(path).ok()?;
        if !meta.is_file() || meta.len() == 0 {
            return None;
        }
        let data = fs::read(path).ok()?;
        Self::load_bytes(data, target_w, target_h)
    }

    pub fn load_bytes(data: Vec<u8>, target_w: i32, target_h: i32) -> Option<Self> {
        let sz = data.len();
        if sz >= 3 && data[0] == 0xFF && data[1] == 0xD8 && data[2] == 0xFF {
            let (erot, eflip) = parse_jpeg_exif(&data);
            let swap = erot == 90 || erot == 270;
            let dec = decode_jpeg(&data, target_w, target_h, swap)?;
            return Some(Self::from_static(dec, erot, eflip));
        }
        if sz >= 8 && &data[..8] == b"\x89PNG\r\n\x1a\n" {
            let dec = decode_png(&data)?;
            return Some(Self::from_static(dec, 0, false));
        }
        if sz >= 12 && &data[..4] == b"RIFF" && &data[8..12] == b"WEBP" {
            return match decode_webp(data)? {
                DecodedWebp::Static(dec) => Some(Self::from_static(dec, 0, false)),
                DecodedWebp::Anim(anim) => {
                    let w = anim.width();
                    let h = anim.height();
                    let is_anim = anim.frame_count() > 1;
                    let delay = anim.delay_ms();
                    Some(Self {
                        backing: ImageBacking::Webp(anim),
                        gen_id: next_gen(),
                        w,
                        h,
                        orig_w: w,
                        orig_h: h,
                        fmt: PixFmt::Argb8888,
                        exif_rot: 0,
                        exif_flip_h: false,
                        is_downscaled: false,
                        is_animated: is_anim,
                        playing: is_anim,
                        frame_delay_ms: delay,
                    })
                }
            };
        }
        if sz >= 6 && (&data[..6] == b"GIF87a" || &data[..6] == b"GIF89a") {
            let anim = decode_gif(data)?;
            let w = anim.width();
            let h = anim.height();
            let is_anim = anim.frame_count() > 1;
            let delay = anim.delay_ms();
            return Some(Self {
                backing: ImageBacking::Gif(anim),
                gen_id: next_gen(),
                w,
                h,
                orig_w: w,
                orig_h: h,
                fmt: PixFmt::Argb8888,
                exif_rot: 0,
                exif_flip_h: false,
                is_downscaled: false,
                is_animated: is_anim,
                playing: is_anim,
                frame_delay_ms: delay,
            });
        }
        if sz >= 4 && &data[..4] == b"qoif" {
            return load_qoi(&data);
        }
        if sz >= 2 && data[0] == b'B' && data[1] == b'M' {
            return load_bmp(&data);
        }
        if sz >= 8 && &data[..8] == b"farbfeld" {
            return load_farbfeld(&data);
        }
        if sz >= 3 && data[0] == b'P' && matches!(data[1], b'3' | b'5' | b'6') {
            return load_pnm(&data);
        }
        None
    }

    fn from_static(dec: DecodedStatic, exif_rot: i32, exif_flip_h: bool) -> Self {
        Self {
            backing: ImageBacking::Shm(dec.buf),
            gen_id: next_gen(),
            w: dec.w,
            h: dec.h,
            orig_w: dec.orig_w,
            orig_h: dec.orig_h,
            fmt: if dec.has_alpha {
                PixFmt::Argb8888
            } else {
                PixFmt::Xrgb8888
            },
            exif_rot,
            exif_flip_h,
            is_downscaled: dec.is_downscaled,
            is_animated: false,
            playing: false,
            frame_delay_ms: 100,
        }
    }

    pub fn upgrade_fullres(&mut self, path: &Path) -> bool {
        if !self.is_downscaled {
            return false;
        }
        let Some(full) = Self::load(path, 0, 0) else {
            return false;
        };
        *self = full;
        true
    }

    pub fn next_frame(&mut self) -> bool {
        if !self.is_animated {
            return false;
        }
        let delay = match &mut self.backing {
            ImageBacking::Gif(anim) => anim.next_frame(),
            ImageBacking::Webp(anim) => anim.next_frame(),
            _ => None,
        };
        let Some(d) = delay else {
            return false;
        };
        self.frame_delay_ms = d;
        self.gen_id = next_gen();
        true
    }
}

pub fn has_supported_ext(path: &str) -> bool {
    const EXTS: [&str; 13] = [
        "jpg", "jpeg", "jpe", "jfif", "png", "webp", "gif", "bmp", "qoi", "ppm", "pgm", "pnm",
        "ff",
    ];
    let Some((_, ext)) = path.rsplit_once('.') else {
        return false;
    };
    !ext.is_empty() && EXTS.iter().any(|e| ext.eq_ignore_ascii_case(e))
}

#[inline(always)]
fn rd16(d: &[u8], off: usize, le: bool) -> u16 {
    if le {
        u16::from_le_bytes([d[off], d[off + 1]])
    } else {
        u16::from_be_bytes([d[off], d[off + 1]])
    }
}

#[inline(always)]
fn rd32(d: &[u8], off: usize, le: bool) -> u32 {
    if le {
        u32::from_le_bytes([d[off], d[off + 1], d[off + 2], d[off + 3]])
    } else {
        u32::from_be_bytes([d[off], d[off + 1], d[off + 2], d[off + 3]])
    }
}

pub fn parse_jpeg_exif(d: &[u8]) -> (i32, bool) {
    const LUT: [(i32, bool); 9] = [
        (0, false),
        (0, false),
        (0, true),
        (180, false),
        (180, true),
        (270, true),
        (90, false),
        (90, true),
        (270, false),
    ];
    let len = d.len();
    if len < 4 || d[0] != 0xFF || d[1] != 0xD8 {
        return (0, false);
    }
    let mut pos = 2usize;
    while pos + 4 <= len {
        if d[pos] != 0xFF {
            return (0, false);
        }
        while pos < len && d[pos] == 0xFF {
            pos += 1;
        }
        if pos >= len {
            return (0, false);
        }
        let m = d[pos];
        pos += 1;
        if m == 0xDA || m == 0xD9 || pos + 2 > len {
            return (0, false);
        }
        let slen = rd16(d, pos, false) as usize;
        if slen < 2 || slen > len - pos {
            return (0, false);
        }
        if m == 0xE1 && slen >= 16 && &d[pos + 2..pos + 8] == b"Exif\0\0" {
            let t = &d[pos + 8..pos + slen];
            if t.len() < 8 || !((t[0] == b'I' && t[1] == b'I') || (t[0] == b'M' && t[1] == b'M')) {
                return (0, false);
            }
            let le = t[0] == b'I';
            let off = rd32(t, 4, le) as usize;
            if off > t.len().saturating_sub(2) {
                return (0, false);
            }
            let cnt = rd16(t, off, le) as usize;
            let mut e = off + 2;
            for _ in 0..cnt {
                if e + 12 > t.len() {
                    break;
                }
                if rd16(t, e, le) == 0x0112 {
                    let v = rd16(t, e + 8, le) as usize;
                    return if (2..=8).contains(&v) {
                        LUT[v]
                    } else {
                        (0, false)
                    };
                }
                e += 12;
            }
            return (0, false);
        }
        pos += slen;
    }
    (0, false)
}

fn load_qoi(d: &[u8]) -> Option<Image> {
    if d.len() < 22 || &d[..4] != b"qoif" {
        return None;
    }
    let w = rd32(d, 4, false);
    let h = rd32(d, 8, false);
    let ch = d[12];
    if (ch != 3 && ch != 4) || !valid_dims(w as u64, h as u64) {
        return None;
    }
    let mut buf = alloc_shm_pixels(w as i32, h as i32)?;
    let out = buf.as_bytes_mut();
    let total = (w as usize).checked_mul(h as usize)?;
    let end = d.len() - 8;
    let mut p = 14usize;
    let mut run = 0u8;
    let mut idx = [[0u8; 4]; 64];
    let (mut r, mut g, mut b, mut a) = (0u8, 0u8, 0u8, 255u8);

    for i in 0..total {
        if run > 0 {
            run -= 1;
        } else if p < end {
            let b1 = d[p];
            p += 1;
            if b1 == 0xFE {
                if p + 3 > end {
                    p = end;
                } else {
                    r = d[p];
                    g = d[p + 1];
                    b = d[p + 2];
                    p += 3;
                }
            } else if b1 == 0xFF {
                if p + 4 > end {
                    p = end;
                } else {
                    r = d[p];
                    g = d[p + 1];
                    b = d[p + 2];
                    a = d[p + 3];
                    p += 4;
                }
            } else if (b1 & 0xC0) == 0x00 {
                let k = (b1 & 63) as usize;
                [r, g, b, a] = idx[k];
            } else if (b1 & 0xC0) == 0x40 {
                r = r.wrapping_add(((b1 >> 4) & 3).wrapping_sub(2));
                g = g.wrapping_add(((b1 >> 2) & 3).wrapping_sub(2));
                b = b.wrapping_add((b1 & 3).wrapping_sub(2));
            } else if (b1 & 0xC0) == 0x80 {
                if p >= end {
                    p = end;
                } else {
                    let b2 = d[p];
                    p += 1;
                    let vg = (b1 & 63).wrapping_sub(32);
                    r = r.wrapping_add(vg.wrapping_sub(8).wrapping_add((b2 >> 4) & 15));
                    g = g.wrapping_add(vg);
                    b = b.wrapping_add(vg.wrapping_sub(8).wrapping_add(b2 & 15));
                }
            } else {
                run = b1 & 63;
            }
            let k = ((r as usize) * 3 + (g as usize) * 5 + (b as usize) * 7 + (a as usize) * 11)
                & 63;
            idx[k] = [r, g, b, a];
        }
        let o = i * 4;
        out[o] = b;
        out[o + 1] = g;
        out[o + 2] = r;
        out[o + 3] = if ch == 4 { a } else { 255 };
    }
    if ch == 4 {
        premul_bgra_bytes(out);
    }
    Some(Image::from_static(
        DecodedStatic {
            buf,
            w: w as i32,
            h: h as i32,
            orig_w: w as i32,
            orig_h: h as i32,
            has_alpha: ch == 4,
            is_downscaled: false,
        },
        0,
        false,
    ))
}

fn load_bmp(d: &[u8]) -> Option<Image> {
    if d.len() < 54 || d[0] != b'B' || d[1] != b'M' {
        return None;
    }
    let off = rd32(d, 10, true) as usize;
    let dib = rd32(d, 14, true);
    let w = rd32(d, 18, true) as i32;
    let hr = rd32(d, 22, true) as i32;
    let bpp = rd16(d, 28, true);
    let comp = rd32(d, 30, true);
    if dib < 40 || off >= d.len() || w <= 0 || hr == 0 || hr == i32::MIN || comp != 0 {
        return None;
    }
    if bpp != 24 && bpp != 32 {
        return None;
    }
    let h = hr.unsigned_abs();
    if !valid_dims(w as u64, h as u64) {
        return None;
    }
    let sbpp = (bpp / 8) as usize;
    let sstr = ((w as usize).checked_mul(sbpp)?.checked_add(3)?) & !3usize;
    if sstr > (d.len() - off) / (h as usize) {
        return None;
    }
    let mut buf = alloc_shm_pixels(w, h as i32)?;
    let out = buf.as_bytes_mut();
    let row_out_bytes = (w as usize) * 4;
    for y in 0..(h as usize) {
        let src_y = if hr < 0 { y } else { (h as usize) - 1 - y };
        let src_row = &d[off + src_y * sstr..off + src_y * sstr + (w as usize) * sbpp];
        let dst_row = &mut out[y * row_out_bytes..(y + 1) * row_out_bytes];
        if sbpp == 4 {
            dst_row.copy_from_slice(src_row);
        } else {
            for (s, o) in src_row
                .as_chunks::<3>()
                .0
                .iter()
                .zip(dst_row.as_chunks_mut::<4>().0.iter_mut())
            {
                o[0] = s[0];
                o[1] = s[1];
                o[2] = s[2];
                o[3] = 255;
            }
        }
    }
    if sbpp == 4 {
        premul_bgra_bytes(out);
    }
    Some(Image::from_static(
        DecodedStatic {
            buf,
            w,
            h: h as i32,
            orig_w: w,
            orig_h: h as i32,
            has_alpha: sbpp == 4,
            is_downscaled: false,
        },
        0,
        false,
    ))
}

fn load_farbfeld(d: &[u8]) -> Option<Image> {
    if d.len() < 16 || &d[..8] != b"farbfeld" {
        return None;
    }
    let w = rd32(d, 8, false);
    let h = rd32(d, 12, false);
    if !valid_dims(w as u64, h as u64) {
        return None;
    }
    let total = (w as usize).checked_mul(h as usize)?;
    if total.checked_mul(8)? > d.len() - 16 {
        return None;
    }
    let mut buf = alloc_shm_pixels(w as i32, h as i32)?;
    let out = buf.as_bytes_mut();
    for (s, o) in d[16..16 + total * 8]
        .as_chunks::<8>()
        .0
        .iter()
        .zip(out.as_chunks_mut::<4>().0.iter_mut())
    {
        o[0] = s[4];
        o[1] = s[2];
        o[2] = s[0];
        o[3] = s[6];
    }
    premul_bgra_bytes(out);
    Some(Image::from_static(
        DecodedStatic {
            buf,
            w: w as i32,
            h: h as i32,
            orig_w: w as i32,
            orig_h: h as i32,
            has_alpha: true,
            is_downscaled: false,
        },
        0,
        false,
    ))
}

fn pnm_int(d: &[u8], pos: &mut usize) -> Option<i32> {
    let sz = d.len();
    while *pos < sz {
        if d[*pos] == b'#' {
            while *pos < sz && d[*pos] != b'\n' {
                *pos += 1;
            }
        } else if d[*pos].is_ascii_whitespace() {
            *pos += 1;
        } else {
            break;
        }
    }
    if *pos >= sz || !d[*pos].is_ascii_digit() {
        return None;
    }
    let mut v = 0i32;
    while *pos < sz && d[*pos].is_ascii_digit() {
        v = v * 10 + (d[*pos] - b'0') as i32;
        *pos += 1;
        if v > 1_000_000 {
            return None;
        }
    }
    Some(v)
}

fn load_pnm(d: &[u8]) -> Option<Image> {
    if d.len() < 7 || d[0] != b'P' || !matches!(d[1], b'3' | b'5' | b'6') {
        return None;
    }
    let kind = d[1];
    let mut pos = 2usize;
    let w = pnm_int(d, &mut pos)?;
    let h = pnm_int(d, &mut pos)?;
    let mv = pnm_int(d, &mut pos)?;
    if mv <= 0 || mv > 255 || pos >= d.len() || !d[pos].is_ascii_whitespace() {
        return None;
    }
    pos += 1;
    if !valid_dims(w as u64, h as u64) {
        return None;
    }
    let total = (w as usize).checked_mul(h as usize)?;
    if (kind == b'6' && total.checked_mul(3)? > d.len() - pos)
        || (kind == b'5' && total > d.len() - pos)
    {
        return None;
    }
    let mut buf = alloc_shm_pixels(w, h)?;
    let out = buf.as_bytes_mut();
    let scale = |c: i32| ((c.clamp(0, mv) * 255) / mv) as u8;
    match kind {
        b'6' => {
            let s = &d[pos..pos + total * 3];
            for (rgb, o) in s
                .as_chunks::<3>()
                .0
                .iter()
                .zip(out.as_chunks_mut::<4>().0.iter_mut())
            {
                o[0] = scale(rgb[2] as i32);
                o[1] = scale(rgb[1] as i32);
                o[2] = scale(rgb[0] as i32);
                o[3] = 255;
            }
        }
        b'5' => {
            let s = &d[pos..pos + total];
            for (&g, o) in s.iter().zip(out.as_chunks_mut::<4>().0.iter_mut()) {
                let v = scale(g as i32);
                o[0] = v;
                o[1] = v;
                o[2] = v;
                o[3] = 255;
            }
        }
        _ => {
            for o in out.as_chunks_mut::<4>().0.iter_mut() {
                let r = pnm_int(d, &mut pos)?;
                let g = pnm_int(d, &mut pos)?;
                let b = pnm_int(d, &mut pos)?;
                o[0] = scale(b);
                o[1] = scale(g);
                o[2] = scale(r);
                o[3] = 255;
            }
        }
    }
    Some(Image::from_static(
        DecodedStatic {
            buf,
            w,
            h,
            orig_w: w,
            orig_h: h,
            has_alpha: false,
            is_downscaled: false,
        },
        0,
        false,
    ))
}
