#![forbid(unsafe_code)]

use kbit::ipc::{IpcServer, send_line};
use kbit::watch::FileWatch;
use kbit_core::{PixFmt, font};
use kimv::config::{self, Config, KeyMatch, Vars, parse_hex_byte, parse_hex_rgb};
use kimv::image::Image;
use kimv::list::FileList;
use kimv::render::{OverlayStyle, Scaling, Upscaling, View, render_frame};
use kimv_codecs::{encode_jpeg_rgb, encode_png};
use std::fs;
use std::os::unix::fs::symlink;
use std::path::PathBuf;
use std::sync::atomic::{AtomicU64, Ordering};

static DIR_SEQ: AtomicU64 = AtomicU64::new(1);

struct TempDir(PathBuf);

impl TempDir {
    fn new(tag: &str) -> Self {
        let id = DIR_SEQ.fetch_add(1, Ordering::Relaxed);
        let p = PathBuf::from(format!("/tmp/kimv-prop-{tag}-{}-{id}", std::process::id()));
        let _ = fs::remove_dir_all(&p);
        fs::create_dir_all(&p).expect("mkdir");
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

struct Rng(u64);

impl Rng {
    fn new(seed: u64) -> Self {
        Self(seed ^ 0x9E37_79B9_7F4A_7C15)
    }

    fn next_u64(&mut self) -> u64 {
        let mut x = self.0;
        x ^= x >> 12;
        x ^= x << 25;
        x ^= x >> 27;
        self.0 = x;
        x.wrapping_mul(0x2545_F491_4F6C_DD1D)
    }

    fn range(&mut self, lo: i32, hi: i32) -> i32 {
        let span = (hi as i64 - lo as i64 + 1) as u64;
        lo + (self.next_u64() % span) as i32
    }

    fn flip(&mut self) -> bool {
        (self.next_u64() & 1) != 0
    }
}

fn inject_jpeg_exif(jpeg: &[u8], orient: u16, little_endian: bool) -> Vec<u8> {
    let mut seg = Vec::with_capacity(32);
    seg.extend_from_slice(&[0xFF, 0xE1, 0x00, 0x22]);
    seg.extend_from_slice(b"Exif\0\0");
    if little_endian {
        seg.extend_from_slice(b"II");
        seg.extend_from_slice(&42u16.to_le_bytes());
        seg.extend_from_slice(&8u32.to_le_bytes());
        seg.extend_from_slice(&1u16.to_le_bytes());
        seg.extend_from_slice(&0x0112u16.to_le_bytes());
        seg.extend_from_slice(&3u16.to_le_bytes());
        seg.extend_from_slice(&1u32.to_le_bytes());
        seg.extend_from_slice(&orient.to_le_bytes());
        seg.extend_from_slice(&[0, 0, 0, 0, 0, 0]);
    } else {
        seg.extend_from_slice(b"MM");
        seg.extend_from_slice(&42u16.to_be_bytes());
        seg.extend_from_slice(&8u32.to_be_bytes());
        seg.extend_from_slice(&1u16.to_be_bytes());
        seg.extend_from_slice(&0x0112u16.to_be_bytes());
        seg.extend_from_slice(&3u16.to_be_bytes());
        seg.extend_from_slice(&1u32.to_be_bytes());
        seg.extend_from_slice(&orient.to_be_bytes());
        seg.extend_from_slice(&[0, 0, 0, 0, 0, 0]);
    }
    let mut out = Vec::with_capacity(jpeg.len() + seg.len());
    out.extend_from_slice(&jpeg[..2]);
    out.extend_from_slice(&seg);
    out.extend_from_slice(&jpeg[2..]);
    out
}

fn expected_corner_for_exif(orient: u16, corner: usize) -> [u8; 3] {
    const COLS: [[u8; 3]; 4] = [[230, 20, 20], [20, 230, 20], [20, 20, 230], [230, 230, 20]];
    const MAP: [[usize; 4]; 9] = [
        [0, 1, 2, 3],
        [0, 1, 2, 3],
        [1, 0, 3, 2],
        [3, 2, 1, 0],
        [2, 3, 0, 1],
        [0, 2, 1, 3],
        [2, 0, 3, 1],
        [3, 1, 2, 0],
        [1, 3, 0, 2],
    ];
    COLS[MAP[orient as usize][corner]]
}

fn color_near_xrgb(px: u32, er: u8, eg: u8, eb: u8) -> bool {
    let r = ((px >> 16) & 255) as i32;
    let g = ((px >> 8) & 255) as i32;
    let b = (px & 255) as i32;
    (r - er as i32).abs() <= 24 && (g - eg as i32).abs() <= 24 && (b - eb as i32).abs() <= 24
}

#[test]
fn prop_jpeg_exif_all_orientations_and_dct() {
    let dir = TempDir::new("exif");
    let (sw, sh) = (64, 32);
    const COLS: [[u8; 3]; 4] = [[230, 20, 20], [20, 230, 20], [20, 20, 230], [230, 230, 20]];
    let mut rgb = vec![0u8; (sw * sh * 3) as usize];
    for y in 0..sh {
        for x in 0..sw {
            let q = usize::from(y >= sh / 2) * 2 + usize::from(x >= sw / 2);
            let off = ((y * sw + x) * 3) as usize;
            rgb[off..off + 3].copy_from_slice(&COLS[q]);
        }
    }
    let base_jpg = encode_jpeg_rgb(&rgb, sw, sh, 95).expect("encode base jpeg");
    let p = dir.join("exif.jpg");

    for orient in 1u16..=8 {
        for &le in &[true, false] {
            let ejpg = inject_jpeg_exif(&base_jpg, orient, le);
            fs::write(&p, &ejpg).expect("write exif jpg");
            let img = Image::load(&p, 0, 0).expect("load exif jpg");
            let swap = matches!(orient, 5..=8);
            let (dw, dh) = if swap { (32, 64) } else { (64, 32) };
            let mut v = View {
                scaling: Scaling::Full,
                ..View::default()
            };
            v.reset(Some(&img), dw, dh);
            let mut fb = vec![0u32; (dw * dh) as usize];
            render_frame(&mut fb, dw, dh, Some(&img), &v, None, None, false, None, -1);

            let coords = [
                (dw / 4, dh / 4),
                (dw * 3 / 4, dh / 4),
                (dw / 4, dh * 3 / 4),
                (dw * 3 / 4, dh * 3 / 4),
            ];
            for (c, (cx, cy)) in coords.into_iter().enumerate() {
                let [er, eg, eb] = expected_corner_for_exif(orient, c);
                let px = fb[(cy * dw + cx) as usize];
                assert!(
                    color_near_xrgb(px, er, eg, eb),
                    "EXIF {orient} le={le} corner {c}: got 0x{px:08x}, exp ({er},{eg},{eb})"
                );
            }
            if orient == 5 {
                assert_eq!(v.wl_transform(Some(&img)), Some(5));
            } else if orient == 7 {
                assert_eq!(v.wl_transform(Some(&img)), Some(7));
            }
        }
    }
}

#[test]
fn prop_dnd_uri_list_parsing_and_fuzz() {
    let dir = TempDir::new("dnd");
    let fnames = [
        "plain.png",
        "my photo 1.png",
        "img#hash.jpg",
        "100%real+pic(1).bmp",
    ];
    let encoded = [
        "plain.png",
        "my%20photo%201.png",
        "img%23hash.jpg",
        "100%25real%2bpic%281%29.bmp",
    ];
    let mut full = Vec::new();
    for f in fnames {
        let p = dir.join(f);
        fs::write(&p, [0, 1, 2, 3]).expect("write dummy");
        full.push(p.to_str().unwrap().to_owned());
    }

    let mut r = Rng::new(0xD0D1);
    for _ in 0..400 {
        let mut payload = String::new();
        let mut expected = Vec::new();
        let nlines = r.range(1, 12);
        for _ in 0..nlines {
            let eol = if r.flip() { "\r\n" } else { "\n" };
            match r.range(0, 7) {
                0 => payload.push_str(&format!("# file://{}/plain.png comment{eol}", dir.0.display())),
                1 => payload.push_str(eol),
                2 => {
                    let fi = r.range(0, 3) as usize;
                    payload.push_str(&format!("file://{}/{}{eol}", dir.0.display(), encoded[fi]));
                    expected.push(full[fi].clone());
                }
                3 => {
                    let fi = r.range(0, 3) as usize;
                    payload.push_str(&format!(
                        "file://localhost{}/{}{eol}",
                        dir.0.display(),
                        encoded[fi]
                    ));
                    expected.push(full[fi].clone());
                }
                4 => {
                    let fi = r.range(0, 3) as usize;
                    payload.push_str(&format!(
                        "file://mybox.local{}/{}{eol}",
                        dir.0.display(),
                        encoded[fi]
                    ));
                    expected.push(full[fi].clone());
                }
                5 => {
                    let fi = r.range(0, 3) as usize;
                    payload.push_str(&format!("{}{eol}", full[fi]));
                    expected.push(full[fi].clone());
                }
                6 => payload.push_str(&format!("file://justhost{eol}")),
                _ => payload.push_str(&format!(
                    "file://{}/no%ZZsuch%2{eol}",
                    dir.0.display()
                )),
            }
        }
        let mut l = FileList::new();
        let added = l.add_uri_list(payload.as_bytes(), false);
        assert_eq!(added, expected.len());
        assert_eq!(l.items, expected);
    }

    let pool = b"file:/%09afAF# -\r\n\0xyz";
    for _ in 0..500 {
        let n = r.range(0, 256) as usize;
        let mut buf = Vec::with_capacity(n);
        for _ in 0..n {
            if r.flip() {
                buf.push(pool[(r.next_u64() as usize) % pool.len()]);
            } else {
                buf.push(r.next_u64() as u8);
            }
        }
        let mut l = FileList::new();
        let _ = l.add_uri_list(&buf, false);
    }
}

#[test]
fn prop_decoders_corrupt_fuzz() {
    let magics: [&[u8]; 8] = [
        b"\xFF\xD8\xFF",
        b"\x89PNG\r\n\x1a\n",
        b"RIFF\x10\x00\x00\x00WEBP",
        b"GIF89a",
        b"qoif",
        b"BM",
        b"farbfeld",
        b"P6\n",
    ];
    let mut r = Rng::new(0xC044);
    for _ in 0..800 {
        let m = magics[(r.next_u64() as usize) % magics.len()];
        let extra = r.range(0, 128) as usize;
        let mut data = Vec::with_capacity(m.len() + extra);
        data.extend_from_slice(m);
        for _ in 0..extra {
            data.push(r.next_u64() as u8);
        }
        let _ = Image::load_bytes(data, 128, 128);
    }
}

#[test]
fn prop_view_math_and_viewport_invariants() {
    let mut r = Rng::new(0x51E7);
    let img = Image::from_pixels(vec![0xFF22_3344; 64 * 48], 64, 48, PixFmt::Xrgb8888).unwrap();
    for _ in 0..1500 {
        let mut v = View {
            scaling: match r.range(0, 3) {
                0 => Scaling::None,
                1 => Scaling::Shrink,
                2 => Scaling::Full,
                _ => Scaling::Crop,
            },
            upscaling: if r.flip() {
                Upscaling::Linear
            } else {
                Upscaling::Nearest
            },
            rotation: (r.range(-4, 4) * 90) as f64,
            flip_h: r.flip(),
            flip_v: r.flip(),
            ..View::default()
        };
        let lw = r.range(1, 2000);
        let lh = r.range(1, 2000);
        let s120 = [120, 150, 180, 240][(r.next_u64() as usize) % 4];
        v.reset(Some(&img), lw, lh);
        v.zoom(r.range(-5, 5) as f64 * 0.5, lw, lh, lw as f64 * 0.5, lh as f64 * 0.5);
        v.pan(r.range(-500, 500) as f64, r.range(-500, 500) as f64);
        v.clamp_pan(Some(&img), lw, lh);
        assert!(v.scale.is_finite() && (0.01..=100.0).contains(&v.scale));
        assert!(v.pan_x.is_finite() && v.pan_y.is_finite());

        let vp = v.calc_viewport(Some(&img), lw, lh, s120);
        if vp.visible && !vp.needs_cpu {
            assert!((0..=7).contains(&vp.wl_transform));
            assert!(vp.dst_x >= 0 && vp.dst_y >= 0 && vp.dst_w > 0 && vp.dst_h > 0);
            assert!(vp.dst_x + vp.dst_w <= lw && vp.dst_y + vp.dst_h <= lh);
            let swap = (vp.wl_transform & 1) != 0;
            let (tw, th) = if swap { (img.h, img.w) } else { (img.w, img.h) };
            assert!(vp.src_x >= 0.0 && vp.src_y >= 0.0 && vp.src_w > 0.0 && vp.src_h > 0.0);
            assert!(vp.src_x + vp.src_w <= tw as f64 + 1e-6);
            assert!(vp.src_y + vp.src_h <= th as f64 + 1e-6);
        }
    }
}

#[test]
fn prop_file_dialog_config_and_binds() {
    let dir = TempDir::new("fd-cfg");
    let cfg_path = dir.join("fd.toml");
    let mut r = Rng::new(0xFD00);

    for _ in 0..200 {
        let fd = r.flip();
        let fdf = r.flip();
        let suppress = r.flip();
        let user_override = r.flip();
        let toml = format!(
            "[options]\nfile_dialog = {fd}\nfile_dialog_floating = {fdf}\nsuppress_default_binds = {suppress}\n{}",
            if user_override {
                "[binds]\n\"<Ctrl+o>\" = \"quit\"\n"
            } else {
                ""
            }
        );
        fs::write(&cfg_path, toml).expect("write toml");
        let mut cfg = Config::new();
        assert!(cfg.load_file(&cfg_path));
        if !cfg.suppress_default_binds {
            let mut copy = cfg.clone();
            copy.add_default_binds();
        }
        let mut loaded = Config::new();
        assert!(loaded.load_file(&cfg_path));
        if !loaded.suppress_default_binds {
            let saved_binds = loaded.binds.clone();
            loaded.add_default_binds();
            for (k, v) in saved_binds {
                loaded.set_bind(&k, &v);
            }
        }
        assert_eq!(loaded.file_dialog, fd);
        assert_eq!(loaded.file_dialog_floating, fdf);
        let res = loaded.match_key("<Ctrl+o>");
        if user_override {
            assert_eq!(res, (KeyMatch::Exact, Some("quit")));
        } else if fd && !suppress {
            assert_eq!(res, (KeyMatch::Exact, Some("open_dialog")));
        } else {
            assert_eq!(res, (KeyMatch::None, None));
        }
    }
}

#[test]
fn invariants_counterexamples_all() {
    let dir = TempDir::new("invariants");

    {
        let cdir = dir.join("c3_loop");
        fs::create_dir(&cdir).unwrap();
        let clink = cdir.join("self");
        let _ = symlink(&cdir, &clink);
        let mut l = FileList::new();
        l.add_path(cdir.to_str().unwrap(), true);
    }

    {
        let mut bmp = vec![0u8; 58];
        bmp[0] = b'B';
        bmp[1] = b'M';
        bmp[10..14].copy_from_slice(&54u32.to_le_bytes());
        bmp[14..18].copy_from_slice(&40u32.to_le_bytes());
        bmp[18..22].copy_from_slice(&1i32.to_le_bytes());
        bmp[22..26].copy_from_slice(&i32::MIN.to_le_bytes());
        bmp[26..28].copy_from_slice(&1u16.to_le_bytes());
        bmp[28..30].copy_from_slice(&24u16.to_le_bytes());
        assert!(Image::load_bytes(bmp, 0, 0).is_none());
    }

    {
        let img = Image::from_pixels(vec![0xFF32_3232; 4], 2, 2, PixFmt::Xrgb8888).unwrap();
        let mut v = View {
            rotation: f64::NAN,
            ..View::default()
        };
        v.reset(Some(&img), 64, 64);
        v.zoom(f64::NAN, 64, 64, 32.0, 32.0);
        v.pan_x = f64::NAN;
        v.pan_y = f64::INFINITY;
        v.clamp_pan(Some(&img), 64, 64);
        let mut fb = vec![0u32; 64 * 64];
        render_frame(&mut fb, 64, 64, Some(&img), &v, None, None, false, None, -1);

        let mut cfg = Config::new();
        cfg.load_str("[options]\ninitial_pan = [nan, 1e12]\nslideshow_duration = inf\n");
        assert!(v.scale.is_finite() && (0.01..=100.0).contains(&v.scale));
        assert!(v.pan_x.is_finite() && v.pan_y.is_finite());
        assert!(cfg.init_pan_x.is_finite() && (0.0..=1.0).contains(&cfg.init_pan_x));
        assert!(cfg.init_pan_y.is_finite() && (0.0..=1.0).contains(&cfg.init_pan_y));
        assert!(cfg.slideshow_duration.is_finite() && cfg.slideshow_duration <= 86400.0);
    }

    {
        let f0 = dir.join("c7_0.png");
        let f1 = dir.join("c7_1.png");
        fs::write(&f0, [0]).unwrap();
        fs::write(&f1, [1]).unwrap();
        let mut l = FileList::new();
        l.add_path(f0.to_str().unwrap(), false);
        l.add_path(f1.to_str().unwrap(), false);
        l.cur = 1;
        l.loop_input = false;
        l.move_by(i64::MAX);
        assert_eq!(l.cur, 1);
        l.move_by(i64::MIN);
        assert_eq!(l.cur, 0);
        l.loop_input = true;
        l.move_by(i64::MIN);
        assert!(l.cur < l.items.len());
        l.move_by(i64::MAX);
        assert!(l.cur < l.items.len());
    }

    {
        let mut cfg = Config::new();
        cfg.load_str("[options]\nwidth = 99999999\nheight = 24000\n");
        assert!((1..=16384).contains(&cfg.width));
        assert!((1..=16384).contains(&cfg.height));
    }

    {
        let img = Image::from_pixels(vec![0xFFFF_0000; 20 * 20], 20, 20, PixFmt::Xrgb8888).unwrap();
        let v = View {
            scale: 99.95,
            pan_x: 0.5,
            bg_rgb: 0x0011_2233,
            ..View::default()
        };
        let sentinel = 0xFF55_AA77;
        let mut fb = vec![sentinel; 2000 * 4];
        render_frame(&mut fb, 2000, 4, Some(&img), &v, None, None, false, None, -1);
        assert!(fb.iter().all(|&px| px != sentinel));
    }

    {
        let mut l = FileList::new();
        let paths: Vec<String> = (0..3)
            .map(|i| {
                let p = dir.join(&format!("c12_{i}.png"));
                fs::write(&p, [i as u8]).unwrap();
                let s = p.to_str().unwrap().to_owned();
                l.add_path(&s, false);
                s
            })
            .collect();
        l.goto(2);
        l.remove_index(0);
        assert_eq!(l.items.len(), 2);
        assert_eq!(l.current(), Some(paths[1].as_str()));
    }

    {
        let cases: [&[u8]; 2] = [
            &[
                b'q', b'o', b'i', b'f', 0, 0, 0, 4, 0, 0, 0, 1, 3, 0, 0xFE, 255, 0, 0, 0xFE, 0x00,
                0, 0, 0, 0, 0, 0, 0, 1,
            ],
            &[
                b'q', b'o', b'i', b'f', 0, 0, 0, 4, 0, 0, 0, 1, 4, 0, 0xFF, 255, 0, 0, 255, 0xFF,
                0x00, 0x00, 0, 0, 0, 0, 0, 1,
            ],
        ];
        for c in cases {
            if let Some(img) = Image::load_bytes(c.to_vec(), 0, 0) {
                assert_eq!(img.pixel_bgra(2)[2], 255);
            }
        }
    }

    {
        let mut out = Vec::new();
        config::split_commands("exec echo \"a\\\"b\"; quit", |c| out.push(c.to_owned()));
        assert_eq!(out, vec!["exec echo \"a\\\"b\"", "quit"]);
    }

    {
        assert!(parse_hex_rgb("-00001").is_none());
        assert!(parse_hex_rgb("  0x12").is_none());
        assert!(parse_hex_rgb("+00001").is_none());
        assert!(parse_hex_byte("+f").is_none());
        assert!(parse_hex_byte(" f").is_none());
    }

    {
        let img = Image::load_bytes(b"P3\n1 1\n15\n200 200 200\n".to_vec(), 0, 0).expect("p3");
        assert_eq!(img.pixel_bgra(0), [255, 255, 255, 255]);
    }

    {
        let sdir = dir.join("c28");
        fs::create_dir(&sdir).unwrap();
        let realf = sdir.join("z_real.png");
        let linkf = sdir.join("a_link.png");
        fs::write(&realf, [1]).unwrap();
        if symlink(&realf, &linkf).is_ok() {
            let mut l = FileList::new();
            l.add_with_siblings(realf.to_str().unwrap(), false);
            assert_eq!(l.current(), realf.to_str());
        }
    }

    {
        let v = View {
            bg_rgb: 0,
            ..View::default()
        };
        let mut fb = vec![0x1234_5678; 16];
        render_frame(&mut fb, 4, 4, None, &v, None, None, false, None, -1);
        assert_eq!(fb[0], 0xFF00_0000);
    }

    {
        let mut fb = vec![0u32; 64 * 64];
        font::draw_bar(
            &mut fb,
            64,
            64,
            0,
            i32::MAX / 2,
            "hi",
            1,
            0x00FF_FFFF,
            255,
            0,
            255,
        );
    }

    {
        let mut l = FileList::new();
        assert_eq!(l.add_uri_list(b"-\n", false), 0);
    }

    {
        let wf = dir.join("watched.png");
        let png = encode_png(&[255, 0, 0], 1, 1, false).unwrap();
        fs::write(&wf, &png).unwrap();
        let mut w = FileWatch::new();
        assert!(w.watch(&wf));
        assert!(!w.drain());
        fs::write(&wf, &png).unwrap();
        assert!(w.drain());
        w.unwatch();
        assert!(!w.drain());

        let spath = dir.join("kimv.sock");
        let mut srv = IpcServer::new();
        assert!(srv.init(&spath));
        assert!(send_line(&spath, "next"));
        srv.accept();
        let mut got = String::new();
        for i in 0..srv.clients.len() {
            if srv.clients[i].fd >= 0 {
                srv.read_client(i, |line| got = line.to_owned());
            }
        }
        assert_eq!(got, "next");
        srv.close();
    }

    {
        let ov = OverlayStyle {
            visible: true,
            position_bottom: true,
            ..OverlayStyle::default()
        };
        let vars = Vars {
            pid: 7,
            current_file: Some("a.png"),
            scaling_mode: "full",
            current_index: 1,
            file_count: 1,
            width: 10,
            height: 10,
            scale_pct: 100,
            ..Vars::default()
        };
        assert_eq!(config::env_pairs(&vars).len(), 22);
        let mut fb = vec![0u32; 128 * 64];
        render_frame(
            &mut fb,
            128,
            64,
            None,
            &View::default(),
            Some(&ov),
            Some("ok"),
            true,
            Some(":q"),
            2,
        );
    }
}
