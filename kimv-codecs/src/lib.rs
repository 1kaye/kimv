use kbit::wl::ShmBuffer;
use std::ffi::{c_char, c_int, c_ulong, c_void};
use std::ptr::{self, NonNull};

pub const MAX_IMAGE_DIM: u64 = 65535;
pub const MAX_IMAGE_BYTES: u64 = 512 * 1024 * 1024;

#[inline(always)]
pub fn valid_dims(w: u64, h: u64) -> bool {
    if w == 0 || h == 0 || w > MAX_IMAGE_DIM || h > MAX_IMAGE_DIM {
        return false;
    }
    match w.checked_mul(h).and_then(|px| px.checked_mul(4)) {
        Some(bytes) => bytes > 0 && bytes <= MAX_IMAGE_BYTES && bytes <= i32::MAX as u64,
        None => false,
    }
}

pub fn alloc_shm_pixels(w: i32, h: i32) -> Option<ShmBuffer> {
    if w <= 0 || h <= 0 || !valid_dims(w as u64, h as u64) {
        return None;
    }
    let len = (w as usize).checked_mul(h as usize)?;
    ShmBuffer::alloc_u32(len)
}

#[inline]
pub fn premul_bgra_bytes(buf: &mut [u8]) {
    for px in buf.as_chunks_mut::<4>().0.iter_mut() {
        let a = px[3] as u32;
        if a == 255 {
            continue;
        }
        if a == 0 {
            px[0] = 0;
            px[1] = 0;
            px[2] = 0;
            continue;
        }
        for c in &mut px[..3] {
            let v = (*c as u32) * a;
            *c = ((v + 1 + (v >> 8)) >> 8) as u8;
        }
    }
}

pub struct DecodedStatic {
    pub buf: ShmBuffer,
    pub w: i32,
    pub h: i32,
    pub orig_w: i32,
    pub orig_h: i32,
    pub has_alpha: bool,
    pub is_downscaled: bool,
}

const TJPF_RGB: c_int = 0;
const TJPF_BGRX: c_int = 3;
const TJSAMP_420: c_int = 2;
const TJFLAG_FASTDCT: c_int = 2048;

#[repr(C)]
#[derive(Clone, Copy)]
struct TjScalingFactor {
    num: c_int,
    denom: c_int,
}

#[inline(always)]
fn tj_scaled(dim: i32, sf: TjScalingFactor) -> i32 {
    if sf.denom <= 0 {
        return dim;
    }
    (((dim as i64) * (sf.num as i64) + (sf.denom as i64) - 1) / (sf.denom as i64)) as i32
}

unsafe extern "C" {
    fn tjInitDecompress() -> *mut c_void;
    fn tjInitCompress() -> *mut c_void;
    fn tjDestroy(handle: *mut c_void) -> c_int;
    fn tjFree(buffer: *mut u8);
    fn tjDecompressHeader3(
        handle: *mut c_void,
        jpeg_buf: *const u8,
        jpeg_size: c_ulong,
        width: *mut c_int,
        height: *mut c_int,
        jpeg_subsamp: *mut c_int,
        jpeg_colorspace: *mut c_int,
    ) -> c_int;
    fn tjGetScalingFactors(num_scaling_factors: *mut c_int) -> *const TjScalingFactor;
    fn tjDecompress2(
        handle: *mut c_void,
        jpeg_buf: *const u8,
        jpeg_size: c_ulong,
        dst_buf: *mut u8,
        width: c_int,
        pitch: c_int,
        height: c_int,
        pixel_format: c_int,
        flags: c_int,
    ) -> c_int;
    fn tjCompress2(
        handle: *mut c_void,
        src_buf: *const u8,
        width: c_int,
        pitch: c_int,
        height: c_int,
        pixel_format: c_int,
        jpeg_buf: *mut *mut u8,
        jpeg_size: *mut c_ulong,
        jpeg_subsamp: c_int,
        jpeg_qual: c_int,
        flags: c_int,
    ) -> c_int;
}

struct TjHandle(NonNull<c_void>);

impl Drop for TjHandle {
    fn drop(&mut self) {
        unsafe {
            tjDestroy(self.0.as_ptr());
        }
    }
}

pub fn decode_jpeg(
    data: &[u8],
    target_w: i32,
    target_h: i32,
    swap_exif: bool,
) -> Option<DecodedStatic> {
    let tj = TjHandle(NonNull::new(unsafe { tjInitDecompress() })?);
    let (mut ow, mut oh, mut sub, mut cs) = (0i32, 0i32, 0i32, 0i32);
    let rc = unsafe {
        tjDecompressHeader3(
            tj.0.as_ptr(),
            data.as_ptr(),
            data.len() as c_ulong,
            &mut ow,
            &mut oh,
            &mut sub,
            &mut cs,
        )
    };
    if rc != 0 || ow <= 0 || oh <= 0 {
        return None;
    }

    let (tw, th) = if swap_exif {
        (target_h, target_w)
    } else {
        (target_w, target_h)
    };
    let (mut dw, mut dh) = (ow, oh);
    if tw > 0 && th > 0 {
        let mut nsf = 0i32;
        let sfs_ptr = unsafe { tjGetScalingFactors(&mut nsf) };
        if !sfs_ptr.is_null() && nsf > 0 {
            let sfs = unsafe { std::slice::from_raw_parts(sfs_ptr, nsf as usize) };
            for &sf in sfs {
                if sf.num <= 0 || sf.denom <= 0 || sf.num > sf.denom {
                    continue;
                }
                let sw = tj_scaled(ow, sf);
                let sh = tj_scaled(oh, sf);
                if sw > 0
                    && sh > 0
                    && (sw >= tw || sh >= th)
                    && (sw as u64) * (sh as u64) < (dw as u64) * (dh as u64)
                {
                    dw = sw;
                    dh = sh;
                }
            }
        }
    }

    let mut buf = alloc_shm_pixels(dw, dh)?;
    let pitch = dw.checked_mul(4)?;
    let dec_rc = unsafe {
        tjDecompress2(
            tj.0.as_ptr(),
            data.as_ptr(),
            data.len() as c_ulong,
            buf.as_bytes_mut().as_mut_ptr(),
            dw,
            pitch,
            dh,
            TJPF_BGRX,
            TJFLAG_FASTDCT,
        )
    };
    if dec_rc != 0 {
        return None;
    }
    Some(DecodedStatic {
        buf,
        w: dw,
        h: dh,
        orig_w: ow,
        orig_h: oh,
        has_alpha: false,
        is_downscaled: dw < ow || dh < oh,
    })
}

pub fn encode_jpeg_rgb(rgb: &[u8], w: i32, h: i32, quality: i32) -> Option<Vec<u8>> {
    if w <= 0 || h <= 0 || rgb.len() < (w as usize).checked_mul(h as usize)?.checked_mul(3)? {
        return None;
    }
    let tj = TjHandle(NonNull::new(unsafe { tjInitCompress() })?);
    let mut out_ptr: *mut u8 = ptr::null_mut();
    let mut out_len: c_ulong = 0;
    let rc = unsafe {
        tjCompress2(
            tj.0.as_ptr(),
            rgb.as_ptr(),
            w,
            0,
            h,
            TJPF_RGB,
            &mut out_ptr,
            &mut out_len,
            TJSAMP_420,
            quality.clamp(1, 100),
            0,
        )
    };
    if rc != 0 || out_ptr.is_null() || out_len == 0 {
        if !out_ptr.is_null() {
            unsafe { tjFree(out_ptr) };
        }
        return None;
    }
    let bytes = unsafe { std::slice::from_raw_parts(out_ptr, out_len as usize) }.to_vec();
    unsafe { tjFree(out_ptr) };
    Some(bytes)
}

const PNG_IMAGE_VERSION: u32 = 1;
const PNG_FORMAT_FLAG_ALPHA: u32 = 0x01;
const PNG_FORMAT_FLAG_COLOR: u32 = 0x02;
const PNG_FORMAT_FLAG_BGR: u32 = 0x10;
const PNG_FORMAT_RGB: u32 = PNG_FORMAT_FLAG_COLOR;
const PNG_FORMAT_RGBA: u32 = PNG_FORMAT_FLAG_COLOR | PNG_FORMAT_FLAG_ALPHA;
const PNG_FORMAT_BGRA: u32 = PNG_FORMAT_FLAG_COLOR | PNG_FORMAT_FLAG_BGR | PNG_FORMAT_FLAG_ALPHA;

#[repr(C)]
struct PngImage {
    opaque: *mut c_void,
    version: u32,
    width: u32,
    height: u32,
    format: u32,
    flags: u32,
    colormap_entries: u32,
    warning_or_error: u32,
    message: [c_char; 64],
}

impl Default for PngImage {
    fn default() -> Self {
        Self {
            opaque: ptr::null_mut(),
            version: PNG_IMAGE_VERSION,
            width: 0,
            height: 0,
            format: 0,
            flags: 0,
            colormap_entries: 0,
            warning_or_error: 0,
            message: [0; 64],
        }
    }
}

impl Drop for PngImage {
    fn drop(&mut self) {
        unsafe {
            png_image_free(self);
        }
    }
}

unsafe extern "C" {
    fn png_image_begin_read_from_memory(
        image: *mut PngImage,
        memory: *const c_void,
        size: usize,
    ) -> c_int;
    fn png_image_finish_read(
        image: *mut PngImage,
        background: *const c_void,
        buffer: *mut c_void,
        row_stride: i32,
        colormap: *mut c_void,
    ) -> c_int;
    fn png_image_write_to_memory(
        image: *mut PngImage,
        memory: *mut c_void,
        memory_bytes: *mut usize,
        convert_to_8_bit: c_int,
        buffer: *const c_void,
        row_stride: i32,
        colormap: *const c_void,
    ) -> c_int;
    fn png_image_free(image: *mut PngImage);
}

pub fn decode_png(data: &[u8]) -> Option<DecodedStatic> {
    let mut pi = PngImage::default();
    if unsafe { png_image_begin_read_from_memory(&mut pi, data.as_ptr().cast(), data.len()) } == 0 {
        return None;
    }
    let alpha = (pi.format & PNG_FORMAT_FLAG_ALPHA) != 0;
    pi.format = PNG_FORMAT_BGRA;
    let (w, h) = (pi.width, pi.height);
    if !valid_dims(w as u64, h as u64) {
        return None;
    }
    let mut buf = alloc_shm_pixels(w as i32, h as i32)?;
    let stride = (w as i32).checked_mul(4)?;
    let ok = unsafe {
        png_image_finish_read(
            &mut pi,
            ptr::null(),
            buf.as_bytes_mut().as_mut_ptr().cast(),
            stride,
            ptr::null_mut(),
        )
    };
    if ok == 0 {
        return None;
    }
    if alpha {
        premul_bgra_bytes(buf.as_bytes_mut());
    }
    Some(DecodedStatic {
        buf,
        w: w as i32,
        h: h as i32,
        orig_w: w as i32,
        orig_h: h as i32,
        has_alpha: alpha,
        is_downscaled: false,
    })
}

pub fn encode_png(pixels: &[u8], w: u32, h: u32, alpha: bool) -> Option<Vec<u8>> {
    let ch = if alpha { 4usize } else { 3usize };
    let need = (w as usize).checked_mul(h as usize)?.checked_mul(ch)?;
    if w == 0 || h == 0 || pixels.len() < need {
        return None;
    }
    let mut pi = PngImage {
        width: w,
        height: h,
        format: if alpha { PNG_FORMAT_RGBA } else { PNG_FORMAT_RGB },
        ..PngImage::default()
    };
    let stride = (w as i32).checked_mul(ch as i32)?;
    let mut out_len = 0usize;
    unsafe {
        png_image_write_to_memory(
            &mut pi,
            ptr::null_mut(),
            &mut out_len,
            0,
            pixels.as_ptr().cast(),
            stride,
            ptr::null(),
        );
    }
    if out_len == 0 {
        return None;
    }
    let mut out = vec![0u8; out_len];
    let ok = unsafe {
        png_image_write_to_memory(
            &mut pi,
            out.as_mut_ptr().cast(),
            &mut out_len,
            0,
            pixels.as_ptr().cast(),
            stride,
            ptr::null(),
        )
    };
    if ok == 0 {
        return None;
    }
    out.truncate(out_len);
    Some(out)
}

const WEBP_DECODER_ABI_VERSION: c_int = 0x0210;
const WEBP_DEMUX_ABI_VERSION: c_int = 0x0107;
const MODE_BGRA_PREMUL: c_int = 8;

#[repr(C)]
#[derive(Default)]
struct WebPBitstreamFeatures {
    width: c_int,
    height: c_int,
    has_alpha: c_int,
    has_animation: c_int,
    format: c_int,
    pad: [u32; 5],
}

#[repr(C)]
struct WebPData {
    bytes: *const u8,
    size: usize,
}

#[repr(C)]
#[derive(Default)]
struct WebPAnimDecoderOptions {
    color_mode: c_int,
    use_threads: c_int,
    padding: [u32; 7],
}

#[repr(C)]
#[derive(Default)]
struct WebPAnimInfo {
    canvas_width: u32,
    canvas_height: u32,
    loop_count: u32,
    bgcolor: u32,
    frame_count: u32,
    pad: [u32; 4],
}

unsafe extern "C" {
    fn WebPGetFeaturesInternal(
        data: *const u8,
        data_size: usize,
        features: *mut WebPBitstreamFeatures,
        abi_version: c_int,
    ) -> c_int;
    fn WebPDecodeBGRAInto(
        data: *const u8,
        data_size: usize,
        output_buffer: *mut u8,
        output_buffer_size: usize,
        output_stride: c_int,
    ) -> *mut u8;
    fn WebPAnimDecoderOptionsInitInternal(
        opts: *mut WebPAnimDecoderOptions,
        abi_version: c_int,
    ) -> c_int;
    fn WebPAnimDecoderNewInternal(
        webp_data: *const WebPData,
        dec_options: *const WebPAnimDecoderOptions,
        abi_version: c_int,
    ) -> *mut c_void;
    fn WebPAnimDecoderGetInfo(dec: *const c_void, info: *mut WebPAnimInfo) -> c_int;
    fn WebPAnimDecoderHasMoreFrames(dec: *const c_void) -> c_int;
    fn WebPAnimDecoderReset(dec: *mut c_void);
    fn WebPAnimDecoderGetNext(
        dec: *mut c_void,
        buf: *mut *mut u8,
        timestamp: *mut c_int,
    ) -> c_int;
    fn WebPAnimDecoderDelete(dec: *mut c_void);
}

pub struct WebpAnim {
    dec: NonNull<c_void>,
    _data: Box<[u8]>,
    w: i32,
    h: i32,
    frame_count: u32,
    prev_ts: i32,
    delay_ms: i32,
    frame: Vec<u32>,
}

impl Drop for WebpAnim {
    fn drop(&mut self) {
        unsafe {
            WebPAnimDecoderDelete(self.dec.as_ptr());
        }
    }
}

impl WebpAnim {
    pub fn width(&self) -> i32 {
        self.w
    }

    pub fn height(&self) -> i32 {
        self.h
    }

    pub fn frame_count(&self) -> u32 {
        self.frame_count
    }

    pub fn delay_ms(&self) -> i32 {
        self.delay_ms
    }

    pub fn pixels(&self) -> &[u32] {
        &self.frame
    }

    pub fn next_frame(&mut self) -> Option<i32> {
        if unsafe { WebPAnimDecoderHasMoreFrames(self.dec.as_ptr()) } == 0 {
            unsafe { WebPAnimDecoderReset(self.dec.as_ptr()) };
            self.prev_ts = 0;
        }
        let mut ptr_buf: *mut u8 = ptr::null_mut();
        let mut ts: c_int = 0;
        if unsafe { WebPAnimDecoderGetNext(self.dec.as_ptr(), &mut ptr_buf, &mut ts) } == 0
            || ptr_buf.is_null()
        {
            return None;
        }
        let bytes = self.frame.len() * 4;
        let src = unsafe { std::slice::from_raw_parts(ptr_buf, bytes) };
        let dst = unsafe {
            std::slice::from_raw_parts_mut(self.frame.as_mut_ptr().cast::<u8>(), bytes)
        };
        dst.copy_from_slice(src);
        let delta = ts.saturating_sub(self.prev_ts);
        self.prev_ts = ts;
        self.delay_ms = if delta > 0 { delta } else { 100 };
        Some(self.delay_ms)
    }
}

pub enum DecodedWebp {
    Static(DecodedStatic),
    Anim(WebpAnim),
}

pub fn decode_webp(data: Vec<u8>) -> Option<DecodedWebp> {
    let mut f = WebPBitstreamFeatures::default();
    if unsafe {
        WebPGetFeaturesInternal(data.as_ptr(), data.len(), &mut f, WEBP_DECODER_ABI_VERSION)
    } != 0
    {
        return None;
    }
    if f.has_animation == 0 {
        let mut buf = alloc_shm_pixels(f.width, f.height)?;
        let stride = f.width.checked_mul(4)?;
        let out = unsafe {
            WebPDecodeBGRAInto(
                data.as_ptr(),
                data.len(),
                buf.as_bytes_mut().as_mut_ptr(),
                buf.byte_len(),
                stride,
            )
        };
        if out.is_null() {
            return None;
        }
        if f.has_alpha != 0 {
            premul_bgra_bytes(buf.as_bytes_mut());
        }
        return Some(DecodedWebp::Static(DecodedStatic {
            buf,
            w: f.width,
            h: f.height,
            orig_w: f.width,
            orig_h: f.height,
            has_alpha: f.has_alpha != 0,
            is_downscaled: false,
        }));
    }

    let boxed = data.into_boxed_slice();
    let mut opt = WebPAnimDecoderOptions::default();
    if unsafe { WebPAnimDecoderOptionsInitInternal(&mut opt, WEBP_DEMUX_ABI_VERSION) } == 0 {
        return None;
    }
    opt.color_mode = MODE_BGRA_PREMUL;
    opt.use_threads = 0;

    let wd = WebPData {
        bytes: boxed.as_ptr(),
        size: boxed.len(),
    };
    let dec_raw = unsafe { WebPAnimDecoderNewInternal(&wd, &opt, WEBP_DEMUX_ABI_VERSION) };
    let dec = NonNull::new(dec_raw)?;
    let mut info = WebPAnimInfo::default();
    let got_info = unsafe { WebPAnimDecoderGetInfo(dec.as_ptr(), &mut info) } != 0;
    if !got_info || !valid_dims(info.canvas_width as u64, info.canvas_height as u64) {
        unsafe { WebPAnimDecoderDelete(dec.as_ptr()) };
        return None;
    }
    let w = info.canvas_width as i32;
    let h = info.canvas_height as i32;
    let npx = (w as usize).checked_mul(h as usize)?;
    let mut ptr_buf: *mut u8 = ptr::null_mut();
    let mut ts: c_int = 0;
    if unsafe { WebPAnimDecoderGetNext(dec.as_ptr(), &mut ptr_buf, &mut ts) } == 0
        || ptr_buf.is_null()
    {
        unsafe { WebPAnimDecoderDelete(dec.as_ptr()) };
        return None;
    }
    let mut frame = vec![0u32; npx];
    let bytes = npx * 4;
    unsafe {
        std::ptr::copy_nonoverlapping(ptr_buf, frame.as_mut_ptr().cast::<u8>(), bytes);
    }
    Some(DecodedWebp::Anim(WebpAnim {
        dec,
        _data: boxed,
        w,
        h,
        frame_count: info.frame_count,
        prev_ts: ts,
        delay_ms: if ts > 0 { ts } else { 100 },
        frame,
    }))
}

const NSGIF_OK: c_int = 0;
const NSGIF_ERR_ANIMATION_END: c_int = 8;
const NSGIF_BITMAP_FMT_B8G8R8A8: c_int = 1;
const NSGIF_INFINITE: u32 = u32::MAX;

#[repr(C)]
#[derive(Default)]
struct NsgifRect {
    x0: u32,
    y0: u32,
    x1: u32,
    y1: u32,
}

#[repr(C)]
struct NsgifInfo {
    width: u32,
    height: u32,
    frame_count: u32,
    loop_max: c_int,
    background: u32,
    global_palette: bool,
}

#[repr(C)]
struct NsgifBitmapCbVt {
    create: unsafe extern "C" fn(c_int, c_int) -> *mut c_void,
    destroy: unsafe extern "C" fn(*mut c_void),
    get_buffer: unsafe extern "C" fn(*mut c_void) -> *mut u8,
    set_opaque: Option<unsafe extern "C" fn(*mut c_void, bool)>,
    test_opaque: Option<unsafe extern "C" fn(*mut c_void) -> bool>,
    modified: Option<unsafe extern "C" fn(*mut c_void)>,
    get_rowspan: Option<unsafe extern "C" fn(*mut c_void) -> u32>,
}

struct GifBitmap {
    pixels: Vec<u32>,
}

unsafe extern "C" fn gif_bm_create(w: c_int, h: c_int) -> *mut c_void {
    if w <= 0 || h <= 0 || !valid_dims(w as u64, h as u64) {
        return ptr::null_mut();
    }
    let Some(npx) = (w as usize).checked_mul(h as usize) else {
        return ptr::null_mut();
    };
    let bm = Box::new(GifBitmap {
        pixels: vec![0u32; npx],
    });
    Box::into_raw(bm).cast()
}

unsafe extern "C" fn gif_bm_destroy(ptr_bm: *mut c_void) {
    if !ptr_bm.is_null() {
        unsafe {
            drop(Box::from_raw(ptr_bm.cast::<GifBitmap>()));
        }
    }
}

unsafe extern "C" fn gif_bm_get_buffer(ptr_bm: *mut c_void) -> *mut u8 {
    if ptr_bm.is_null() {
        return ptr::null_mut();
    }
    unsafe { (*ptr_bm.cast::<GifBitmap>()).pixels.as_mut_ptr().cast() }
}

static GIF_VT: NsgifBitmapCbVt = NsgifBitmapCbVt {
    create: gif_bm_create,
    destroy: gif_bm_destroy,
    get_buffer: gif_bm_get_buffer,
    set_opaque: None,
    test_opaque: None,
    modified: None,
    get_rowspan: None,
};

unsafe extern "C" {
    fn nsgif_create(
        bitmap_vt: *const NsgifBitmapCbVt,
        bitmap_fmt: c_int,
        gif_out: *mut *mut c_void,
    ) -> c_int;
    fn nsgif_destroy(gif: *mut c_void);
    fn nsgif_data_scan(gif: *mut c_void, size: usize, data: *const u8) -> c_int;
    fn nsgif_data_complete(gif: *mut c_void);
    fn nsgif_get_info(gif: *const c_void) -> *const NsgifInfo;
    fn nsgif_reset(gif: *mut c_void) -> c_int;
    fn nsgif_frame_prepare(
        gif: *mut c_void,
        area: *mut NsgifRect,
        delay_cs: *mut u32,
        frame_new: *mut u32,
    ) -> c_int;
    fn nsgif_frame_decode(
        gif: *mut c_void,
        frame: u32,
        bitmap: *mut *mut c_void,
    ) -> c_int;
}

pub struct GifAnim {
    gif: NonNull<c_void>,
    _data: Box<[u8]>,
    w: i32,
    h: i32,
    frame_count: u32,
    delay_ms: i32,
    frame: Vec<u32>,
}

impl Drop for GifAnim {
    fn drop(&mut self) {
        unsafe {
            nsgif_destroy(self.gif.as_ptr());
        }
    }
}

impl GifAnim {
    pub fn width(&self) -> i32 {
        self.w
    }

    pub fn height(&self) -> i32 {
        self.h
    }

    pub fn frame_count(&self) -> u32 {
        self.frame_count
    }

    pub fn delay_ms(&self) -> i32 {
        self.delay_ms
    }

    pub fn pixels(&self) -> &[u32] {
        &self.frame
    }

    fn decode_into_frame(
        gif: *mut c_void,
        frame: &mut [u32],
    ) -> Option<i32> {
        let mut area = NsgifRect::default();
        let mut dcs = 0u32;
        let mut idx = 0u32;
        let mut err = unsafe { nsgif_frame_prepare(gif, &mut area, &mut dcs, &mut idx) };
        if err == NSGIF_ERR_ANIMATION_END {
            let _ = unsafe { nsgif_reset(gif) };
            err = unsafe { nsgif_frame_prepare(gif, &mut area, &mut dcs, &mut idx) };
        }
        if err != NSGIF_OK {
            return None;
        }
        let mut bm_ptr: *mut c_void = ptr::null_mut();
        if unsafe { nsgif_frame_decode(gif, idx, &mut bm_ptr) } != NSGIF_OK || bm_ptr.is_null() {
            return None;
        }
        let bm = unsafe { &*bm_ptr.cast::<GifBitmap>() };
        if bm.pixels.len() < frame.len() {
            return None;
        }
        frame.copy_from_slice(&bm.pixels[..frame.len()]);
        let bytes = unsafe {
            std::slice::from_raw_parts_mut(frame.as_mut_ptr().cast::<u8>(), frame.len() * 4)
        };
        premul_bgra_bytes(bytes);
        let delay = if dcs == NSGIF_INFINITE || dcs == 0 {
            100
        } else {
            (dcs.min(86_400_000) * 10) as i32
        };
        Some(delay)
    }

    pub fn next_frame(&mut self) -> Option<i32> {
        let d = Self::decode_into_frame(self.gif.as_ptr(), &mut self.frame)?;
        self.delay_ms = d;
        Some(d)
    }
}

pub fn decode_gif(data: Vec<u8>) -> Option<GifAnim> {
    let boxed = data.into_boxed_slice();
    let mut gif_raw: *mut c_void = ptr::null_mut();
    if unsafe { nsgif_create(&GIF_VT, NSGIF_BITMAP_FMT_B8G8R8A8, &mut gif_raw) } != NSGIF_OK {
        return None;
    }
    let gif = NonNull::new(gif_raw)?;
    unsafe {
        let _ = nsgif_data_scan(gif.as_ptr(), boxed.len(), boxed.as_ptr());
        nsgif_data_complete(gif.as_ptr());
    }
    let info_ptr = unsafe { nsgif_get_info(gif.as_ptr()) };
    if info_ptr.is_null() {
        unsafe { nsgif_destroy(gif.as_ptr()) };
        return None;
    }
    let (w, h, frame_count) = unsafe {
        let info = &*info_ptr;
        (info.width, info.height, info.frame_count)
    };
    if !valid_dims(w as u64, h as u64) || frame_count == 0 {
        unsafe { nsgif_destroy(gif.as_ptr()) };
        return None;
    }
    let Some(npx) = (w as usize).checked_mul(h as usize) else {
        unsafe { nsgif_destroy(gif.as_ptr()) };
        return None;
    };
    let mut frame = vec![0u32; npx];
    let Some(delay_ms) = GifAnim::decode_into_frame(gif.as_ptr(), &mut frame) else {
        unsafe { nsgif_destroy(gif.as_ptr()) };
        return None;
    };
    Some(GifAnim {
        gif,
        _data: boxed,
        w: w as i32,
        h: h as i32,
        frame_count,
        delay_ms,
        frame,
    })
}
