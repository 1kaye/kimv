#![forbid(unsafe_code)]

use kbit_core::{KEY_LEFT, PixFmt};
use kimv::config::{self, Config, KeyMatch, Vars};
use kimv::image::Image;
use kimv::list::{FileList, expand_glob};
use kimv::render::{OverlayStyle, Scaling, Upscaling, View, render_frame};
use kimv_codecs::{encode_jpeg_rgb, encode_png};
use std::fs;
use std::path::{Path, PathBuf};

struct TempDir(PathBuf);

impl TempDir {
    fn new(tag: &str) -> Self {
        let p = PathBuf::from(format!("/tmp/kimv-rs-{tag}-{}", std::process::id()));
        let _ = fs::remove_dir_all(&p);
        fs::create_dir_all(&p).expect("create temp dir");
        Self(p)
    }

    fn join(&self, name: &str) -> PathBuf {
        self.0.join(name)
    }
}

impl Drop for TempDir {
    fn drop(&mut self) {
        let _ = fs::remove_dir_all(&self.0);
    }
}

fn make_test_png(path: &Path, w: u32, h: u32, alpha: bool) {
    let ch = if alpha { 4 } else { 3 };
    let mut buf = vec![0u8; (w * h) as usize * ch];
    for px in buf.chunks_exact_mut(ch) {
        px[0] = 200;
        px[1] = 100;
        px[2] = 50;
        if alpha {
            px[3] = 128;
        }
    }
    let bytes = encode_png(&buf, w, h, alpha).expect("encode_png");
    fs::write(path, bytes).expect("write png");
}

fn make_test_jpeg(path: &Path, w: i32, h: i32) {
    let mut rgb = vec![0u8; (w * h * 3) as usize];
    for px in rgb.as_chunks_mut::<3>().0.iter_mut() {
        *px = [220, 40, 20];
    }
    let bytes = encode_jpeg_rgb(&rgb, w, h, 90).expect("encode_jpeg");
    fs::write(path, bytes).expect("write jpeg");
}

fn make_test_webp_1x1(path: &Path) {
    let webp: [u8; 36] = [
        b'R', b'I', b'F', b'F', 28, 0, 0, 0, b'W', b'E', b'B', b'P', b'V', b'P', b'8', b'L', 15, 0,
        0, 0, 0x2f, 0x00, 0x00, 0x00, 0x00, 0x07, 0x10, 0x11, 0x11, 0x88, 0x88, 0xfe, 0x07, 0x00,
        0x00, 0x00,
    ];
    fs::write(path, webp).expect("write webp");
}

fn make_test_ppm(path: &Path, w: usize, h: usize) {
    let mut out = format!("P6\n{w} {h}\n255\n").into_bytes();
    for _ in 0..(w * h) {
        out.extend_from_slice(&[10, 20, 240]);
    }
    fs::write(path, out).expect("write ppm");
}

fn make_test_bmp(path: &Path, w: i32, h: i32) {
    let stride = ((w as u32 * 3 + 3) & !3) as usize;
    let img_sz = stride * (h as usize);
    let fsz = (54 + img_sz) as u32;
    let mut buf = vec![0u8; fsz as usize];
    buf[0] = b'B';
    buf[1] = b'M';
    buf[2..6].copy_from_slice(&fsz.to_le_bytes());
    buf[10..14].copy_from_slice(&54u32.to_le_bytes());
    buf[14..18].copy_from_slice(&40u32.to_le_bytes());
    buf[18..22].copy_from_slice(&w.to_le_bytes());
    buf[22..26].copy_from_slice(&h.to_le_bytes());
    buf[26..28].copy_from_slice(&1u16.to_le_bytes());
    buf[28..30].copy_from_slice(&24u16.to_le_bytes());
    for y in 0..(h as usize) {
        for x in 0..(w as usize) {
            let off = 54 + y * stride + x * 3;
            buf[off] = 0x11;
            buf[off + 1] = 0x22;
            buf[off + 2] = 0xEE;
        }
    }
    fs::write(path, buf).expect("write bmp");
}

fn make_test_farbfeld(path: &Path, w: u32, h: u32) {
    let mut buf = vec![0u8; 16 + (w * h) as usize * 8];
    buf[0..8].copy_from_slice(b"farbfeld");
    buf[8..12].copy_from_slice(&w.to_be_bytes());
    buf[12..16].copy_from_slice(&h.to_be_bytes());
    for i in 0..(w * h) as usize {
        let p = 16 + i * 8;
        buf[p] = 0xAA;
        buf[p + 2] = 0xBB;
        buf[p + 4] = 0xCC;
        buf[p + 6] = 0xFF;
    }
    fs::write(path, buf).expect("write farbfeld");
}

fn make_test_qoi(path: &Path) {
    let qoi: [u8; 30] = [
        b'q', b'o', b'i', b'f', 0, 0, 0, 2, 0, 0, 0, 1, 3, 0, 0xFE, 255, 0, 0, 0xFE, 0, 255, 0, 0,
        0, 0, 0, 0, 0, 0, 1,
    ];
    fs::write(path, qoi).expect("write qoi");
}

fn make_test_gif(path: &Path) {
    let gif: [u8; 79] = [
        b'G', b'I', b'F', b'8', b'9', b'a', 1, 0, 1, 0, 0x80, 0, 0, 255, 0, 0, 0, 0, 255, 0x21,
        0xFF, 11, b'N', b'E', b'T', b'S', b'C', b'A', b'P', b'E', b'2', b'.', b'0', 3, 1, 0, 0, 0,
        0x21, 0xF9, 4, 0x04, 5, 0, 0, 0, 0x2C, 0, 0, 0, 0, 1, 0, 1, 0, 0, 2, 2, 0x44, 0x01, 0,
        0x21, 0xF9, 4, 0x04, 8, 0, 0, 0, 0x2C, 0, 0, 0, 0, 1, 0, 1, 0, 0,
    ];
    let mut v = gif.to_vec();
    v.extend_from_slice(&[2, 2, 0x4C, 0x01, 0, 0x3B]);
    fs::write(path, v).expect("write gif");
}

#[test]
fn decoders_all_formats() {
    let dir = TempDir::new("unit-dec");

    let p = dir.join("a.png");
    make_test_png(&p, 32, 24, false);
    let img = Image::load(&p, 0, 0).expect("load png");
    assert_eq!((img.w, img.h), (32, 24));
    assert_eq!(img.fmt, PixFmt::Xrgb8888);
    assert!(img.shm_fd() >= 0 && img.gen_id > 0);
    assert_eq!(img.pixel_bgra(0), [50, 100, 200, 255]);

    let p = dir.join("alpha.png");
    make_test_png(&p, 16, 16, true);
    let img = Image::load(&p, 0, 0).expect("load alpha png");
    assert_eq!(img.fmt, PixFmt::Argb8888);
    assert!(img.shm_fd() >= 0);
    assert_eq!(img.pixel_bgra(0), [25, 50, 100, 128]);

    let p = dir.join("big.jpg");
    make_test_jpeg(&p, 1600, 1200);
    let mut img = Image::load(&p, 400, 300).expect("load jpeg");
    assert_eq!((img.orig_w, img.orig_h), (1600, 1200));
    assert!(img.is_downscaled && img.w < 1600 && img.w >= 400);
    assert_eq!(img.fmt, PixFmt::Xrgb8888);
    assert!(img.shm_fd() >= 0);
    let g0 = img.gen_id;
    assert!(img.upgrade_fullres(&p));
    assert!(!img.is_downscaled && img.w == 1600 && img.h == 1200 && img.gen_id > g0);

    let p = dir.join("w.webp");
    make_test_webp_1x1(&p);
    let img = Image::load(&p, 0, 0).expect("load webp");
    assert_eq!((img.w, img.h), (1, 1));
    assert!(img.shm_fd() >= 0);

    let p = dir.join("c.ppm");
    make_test_ppm(&p, 8, 6);
    let img = Image::load(&p, 0, 0).expect("load ppm");
    assert_eq!((img.w, img.h), (8, 6));
    assert_eq!(img.fmt, PixFmt::Xrgb8888);
    assert_eq!(img.pixel_bgra(0), [240, 20, 10, 255]);

    let p = dir.join("d.bmp");
    make_test_bmp(&p, 7, 5);
    let img = Image::load(&p, 0, 0).expect("load bmp");
    assert_eq!((img.w, img.h), (7, 5));
    assert_eq!(img.pixel_bgra(0), [0x11, 0x22, 0xEE, 255]);

    let p = dir.join("e.ff");
    make_test_farbfeld(&p, 4, 4);
    let img = Image::load(&p, 0, 0).expect("load farbfeld");
    assert_eq!((img.w, img.h), (4, 4));
    assert_eq!(img.fmt, PixFmt::Argb8888);
    assert_eq!(img.pixel_bgra(0), [0xCC, 0xBB, 0xAA, 0xFF]);

    let p = dir.join("f.qoi");
    make_test_qoi(&p);
    let img = Image::load(&p, 0, 0).expect("load qoi");
    assert_eq!((img.w, img.h), (2, 1));
    assert_eq!(img.fmt, PixFmt::Xrgb8888);
    assert_eq!(img.pixel_bgra(0)[2], 255);
    assert_eq!(img.pixel_bgra(1)[1], 255);

    let p = dir.join("anim.gif");
    make_test_gif(&p);
    let mut img = Image::load(&p, 0, 0).expect("load gif");
    assert!(img.is_animated && img.w == 1 && img.h == 1 && img.shm_fd() == -1);
    assert_eq!(img.pixel_bgra(0)[2], 255);
    assert_eq!(img.pixel_bgra(0)[0], 0);
    let ag0 = img.gen_id;
    assert!(img.next_frame());
    assert!(img.gen_id > ag0);
    assert_eq!(img.pixel_bgra(0)[0], 255);
    assert_eq!(img.pixel_bgra(0)[2], 0);

    let p = dir.join("bad.png");
    fs::write(&p, b"\x89PNG\r\n\x1a\nCORRUPT").expect("write corrupt");
    assert!(Image::load(&p, 0, 0).is_none());
}

#[test]
fn renderer_scaling_viewporter_and_overlay() {
    let dir = TempDir::new("unit-ren");
    let p = dir.join("a.png");
    make_test_png(&p, 32, 24, false);
    let img = Image::load(&p, 0, 0).expect("load png");

    let mut view = View {
        bg_rgb: 0x0010_2030,
        scaling: Scaling::Full,
        ..View::default()
    };
    let (w, h) = (128, 96);
    let mut fb = vec![0u32; (w * h) as usize];

    view.reset(Some(&img), w, h);
    assert!((view.scale - 4.0).abs() < 1e-6);
    view.pan(40.0, -30.0);
    view.clamp_pan(Some(&img), w, h);
    assert!((view.pan_x - 40.0).abs() < 1e-6 && (view.pan_y - (-30.0)).abs() < 1e-6);

    view.pan(5000.0, 0.0);
    view.clamp_pan(Some(&img), w, h);
    assert!(view.pan_x < 5000.0 && view.pan_x > 100.0);
    view.reset(Some(&img), w, h);

    let ov = OverlayStyle {
        visible: true,
        ..OverlayStyle::default()
    };
    view.upscaling = Upscaling::Nearest;
    render_frame(
        &mut fb,
        w,
        h,
        Some(&img),
        &view,
        Some(&ov),
        Some("[1/1] 32x24 a.png"),
        true,
        Some(":quit"),
        5,
    );
    let cpx = fb[((h / 2) * w + (w / 2)) as usize];
    assert_eq!(cpx & 0x00FF_FFFF, (200 << 16) | (100 << 8) | 50);

    view.rotation = 90.0;
    view.scaling = Scaling::Crop;
    view.upscaling = Upscaling::Linear;
    view.bg_checks = true;
    view.reset(Some(&img), w, h);
    render_frame(
        &mut fb,
        w,
        h,
        Some(&img),
        &view,
        Some(&ov),
        Some("rotated"),
        false,
        None,
        -1,
    );

    let (lw, lh) = (640, 480);
    let mut lfb = vec![0u32; (lw * lh) as usize];
    view.rotation = 0.0;
    view.scaling = Scaling::Full;
    view.upscaling = Upscaling::Linear;
    view.reset(Some(&img), lw, lh);
    render_frame(&mut lfb, lw, lh, Some(&img), &view, None, None, false, None, -1);
    let lcpx = lfb[((lh / 2) * lw + (lw / 2)) as usize];
    assert_eq!(lcpx & 0x00FF_FFFF, (200 << 16) | (100 << 8) | 50);

    view.rotation = 90.0;
    view.reset(Some(&img), w, h);
    assert_eq!(view.wl_transform(Some(&img)), Some(1));
    let vp = view.calc_viewport(Some(&img), w, h, 120);
    assert!(vp.visible && !vp.needs_cpu && vp.wl_transform == 1);
    assert!(vp.dst_x >= 0 && vp.dst_y >= 0 && vp.dst_x + vp.dst_w <= w && vp.dst_y + vp.dst_h <= h);

    view.rotation = 15.0;
    assert_eq!(view.wl_transform(Some(&img)), None);
    let vp = view.calc_viewport(Some(&img), w, h, 120);
    assert!(vp.visible && vp.needs_cpu);
}

#[test]
fn config_keybinds_vars_and_list() {
    let dir = TempDir::new("unit-cfg");
    make_test_png(&dir.join("a.png"), 4, 4, false);
    make_test_ppm(&dir.join("c.ppm"), 4, 4);
    make_test_bmp(&dir.join("d.bmp"), 4, 4);
    make_test_farbfeld(&dir.join("e.ff"), 4, 4);
    make_test_qoi(&dir.join("f.qoi"));
    make_test_gif(&dir.join("anim.gif"));

    let mut cfg = Config::new();
    assert!(cfg.drag_and_drop && cfg.file_dialog && !cfg.browse_directory);
    let toml = "\
        # TOML test config\n\
        [options] # inline comment\n\
        background = \"checks\" # checkerboard\n\
        scaling_mode = 'shrink'\n\
        initial_pan = [25, 75]\n\
        overlay = true\n\
        loop_input = false\n\
        drag_and_drop = false\n\
        file_dialog = false\n\
        browse_directory = true\n\
        [aliases]\n\
        bye = \"quit\"\n\
        [binds]\n\
        gg = \"goto 1\"\n\
        \"<Ctrl+r>\" = \"rotate by 90\"\n";
    assert!(cfg.load_str(toml));
    assert!(cfg.bg_checks);
    assert_eq!(cfg.scaling, Scaling::Shrink);
    assert!((cfg.init_pan_x - 0.25).abs() < 1e-6 && (cfg.init_pan_y - 0.75).abs() < 1e-6);
    assert!(cfg.overlay.visible && !cfg.loop_input && !cfg.drag_and_drop && !cfg.file_dialog && cfg.browse_directory);
    assert_eq!(cfg.resolve_alias("bye"), Some("quit"));

    let mut shipped = Config::new();
    assert!(shipped.load_file(Path::new("assets/config.toml")));
    assert!(shipped.drag_and_drop && shipped.file_dialog && !shipped.browse_directory);
    shipped.add_default_binds();
    assert_eq!(
        shipped.match_key("<Ctrl+o>"),
        (KeyMatch::Exact, Some("open_dialog"))
    );

    assert_eq!(cfg.match_key("g"), (KeyMatch::Prefix, None));
    assert_eq!(cfg.match_key("gg"), (KeyMatch::Exact, Some("goto 1")));
    assert_eq!(
        cfg.match_key("<Ctrl+r>"),
        (KeyMatch::Exact, Some("rotate by 90"))
    );

    assert_eq!(
        config::format_key(b'r' as u32, true, false, false).as_deref(),
        Some("<Ctrl+r>")
    );
    assert_eq!(
        config::format_key(KEY_LEFT, false, false, false).as_deref(),
        Some("<Left>")
    );
    assert_eq!(
        config::format_key(b'q' as u32, false, false, false).as_deref(),
        Some("q")
    );

    let mut parts = Vec::new();
    config::split_commands("pan 10 0; exec echo \"a;b\"; quit", |c| {
        parts.push(c.to_owned())
    });
    assert_eq!(parts, vec!["pan 10 0", "exec echo \"a;b\"", "quit"]);

    let vars = Vars {
        pid: 42,
        current_file: Some("photo.jpg"),
        scaling_mode: "full",
        loading: false,
        current_index: 2,
        file_count: 10,
        width: 1920,
        height: 1080,
        scale_pct: 75,
        slideshow_duration: 0.0,
        slideshow_elapsed: 0.0,
    };
    assert_eq!(
        config::expand_vars(
            "[${imv_current_index}/${imv_file_count}] $imv_width x $kimv_height $imv_current_file",
            &vars
        ),
        "[2/10] 1920 x 1080 photo.jpg"
    );

    let mut list = FileList::new();
    list.add_path(dir.0.to_str().unwrap(), false);
    assert!(list.items.len() >= 6);
    assert!(list.goto(-1));
    assert_eq!(list.cur, list.items.len() - 1);
    assert!(list.move_by(1));
    assert_eq!(list.cur, 0);
    list.loop_input = false;
    assert!(!list.move_by(-1));
    assert!(list.remove_index(0));

    let space_path = dir.join("my photo.png");
    make_test_png(&space_path, 4, 4, false);
    let uri_payload = format!(
        "# comment line\r\nfile://{}/my%20photo.png\r\nfile://localhost{}/a.png\r\n",
        dir.0.display(),
        dir.0.display()
    );
    let mut dlist = FileList::new();
    assert_eq!(dlist.add_uri_list(uri_payload.as_bytes(), false), 2);
    assert_eq!(dlist.items[0], space_path.to_str().unwrap());

    let single_path = dir.join("c.ppm");
    let mut slist = FileList::new();
    slist.add_with_siblings(single_path.to_str().unwrap(), false);
    assert!(slist.items.len() >= 6);
    assert_eq!(slist.current(), single_path.to_str());
    assert!(slist.move_by(1));
    assert_ne!(slist.current(), single_path.to_str());

    let globbed = expand_glob(&format!("{}/*.p*", dir.0.display()));
    assert!(globbed.iter().any(|p| p.ends_with("a.png")));
    assert!(globbed.iter().any(|p| p.ends_with("c.ppm")));
}
