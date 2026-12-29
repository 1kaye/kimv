#![forbid(unsafe_code)]

use kbit::ipc::{IpcServer, socket_path};
use kbit::loop_ev::{EventLoop, LoopControl};
use kbit::picker::{Picker, PickerOpts};
use kbit::watch::FileWatch;
use kbit::wl::{WlCallbacks, WlConfig, WlContent, WlWindow};
use kbit_core::{
    FONT_H, IPC_MAX_CLIENTS, KEY_BACKSPACE, KEY_END, KEY_ESCAPE, KEY_HOME, KEY_KP_ENTER, KEY_LEFT,
    KEY_RETURN, KEY_RIGHT, MOD_ALT, MOD_CTRL, MOD_SHIFT, font, now_ms,
};
use kimv::config::{
    self, Config, KeyMatch, Vars, format_key, parse_bg, parse_scaling_mode, parse_upscaling_mode,
};
use kimv::image::Image;
use kimv::list::{FileList, expand_glob};
use kimv::render::{OverlayStyle, View, render_frame};
use std::cell::RefCell;
use std::io::IsTerminal;
use std::os::fd::RawFd;
use std::path::Path;
use std::process::{Child, Command, ExitCode};
use std::rc::Rc;

const KIMV_VERSION: &str = "0.2.0";
const POLLIN: i16 = 0x1;

#[derive(Clone, Default, PartialEq, Eq)]
struct BarKey {
    lw: i32,
    lh: i32,
    pw: i32,
    ph: i32,
    y: i32,
    cur: i32,
    fs: i32,
    fg: u32,
    bg: u32,
    fga: u8,
    bga: u8,
    text: String,
}

struct App {
    cfg: Config,
    list: FileList,
    img: Option<Image>,
    view: View,
    ctrl: LoopControl,
    ipc: IpcServer,
    picker: Picker,
    watch: FileWatch,
    bar_keys: [Option<BarKey>; 2],
    base_font_scale: i32,
    cached_phys_w: i32,
    cached_phys_h: i32,
    cmd_mode: bool,
    cmd_buf: String,
    cmd_cursor: usize,
    key_seq: String,
    next_anim_ms: i64,
    slideshow_start_ms: i64,
    slideshow_duration: f64,
    refine_at_ms: i64,
    pending_title: Option<String>,
    pending_toggle_fs: bool,
    pending_open_picker: bool,
    pending_unexport_toplevel: bool,
    watched_ipc_clients: [RawFd; IPC_MAX_CLIENTS],
    watched_picker_fd: RawFd,
    refine_timer_id: i32,
    scheduled_refine_at: i64,
    anim_timer_id: i32,
    scheduled_anim_at: i64,
    slideshow_timer_id: i32,
    scheduled_ss_at: i64,
    children: Vec<Child>,
}

impl App {
    fn new(cfg: Config, list: FileList, view: View, ctrl: LoopControl) -> Self {
        let base_font_scale = cfg.overlay.font_scale;
        let slideshow_duration = cfg.slideshow_duration;
        let cached_phys_w = cfg.width;
        let cached_phys_h = cfg.height;
        Self {
            cfg,
            list,
            img: None,
            view,
            ctrl,
            ipc: IpcServer::new(),
            picker: Picker::new(),
            watch: FileWatch::new(),
            bar_keys: [None, None],
            base_font_scale,
            cached_phys_w,
            cached_phys_h,
            cmd_mode: false,
            cmd_buf: String::new(),
            cmd_cursor: 0,
            key_seq: String::new(),
            next_anim_ms: 0,
            slideshow_start_ms: 0,
            slideshow_duration,
            refine_at_ms: 0,
            pending_title: None,
            pending_toggle_fs: false,
            pending_open_picker: false,
            pending_unexport_toplevel: false,
            watched_ipc_clients: [-1; IPC_MAX_CLIENTS],
            watched_picker_fd: -1,
            refine_timer_id: -1,
            scheduled_refine_at: 0,
            anim_timer_id: -1,
            scheduled_anim_at: 0,
            slideshow_timer_id: -1,
            scheduled_ss_at: 0,
            children: Vec::new(),
        }
    }

    fn mark_dirty(&self) {
        self.ctrl.mark_dirty();
    }

    fn win_phys(&self) -> (i32, i32) {
        let w = if self.cached_phys_w > 0 {
            self.cached_phys_w
        } else {
            self.cfg.width
        };
        let h = if self.cached_phys_h > 0 {
            self.cached_phys_h
        } else {
            self.cfg.height
        };
        (w, h)
    }

    fn make_vars(&self) -> Vars<'_> {
        let swap = self
            .img
            .as_ref()
            .is_some_and(|i| i.exif_rot == 90 || i.exif_rot == 270);
        let el = if self.slideshow_duration > 0.0 {
            ((now_ms() - self.slideshow_start_ms) as f64 / 1000.0).max(0.0)
        } else {
            0.0
        };
        let (w, h, scale_pct) = match &self.img {
            Some(img) => (
                if swap { img.orig_h } else { img.orig_w },
                if swap { img.orig_w } else { img.orig_h },
                (self.view.scale * 100.0).round() as i32,
            ),
            None => (0, 0, 0),
        };
        Vars {
            pid: std::process::id() as i32,
            current_file: self.list.current(),
            scaling_mode: self.view.scaling.name(),
            loading: false,
            current_index: if self.list.items.is_empty() {
                0
            } else {
                self.list.cur + 1
            },
            file_count: self.list.items.len(),
            width: w,
            height: h,
            scale_pct,
            slideshow_duration: self.slideshow_duration,
            slideshow_elapsed: el,
        }
    }

    fn queue_title_update(&mut self) {
        let title = {
            let vars = self.make_vars();
            config::expand_vars(&self.cfg.title_text, &vars)
        };
        self.pending_title = Some(if title.is_empty() {
            "kimv".to_owned()
        } else {
            title
        });
    }

    fn watch_file(&mut self, path: Option<&str>) {
        match path {
            Some(p) if !p.is_empty() => {
                self.watch.watch(Path::new(p));
            }
            _ => self.watch.unwatch(),
        }
    }

    fn load_current_image(&mut self, preserve_view: bool) {
        let (tw, th) = self.win_phys();
        let mut loaded_path: Option<String> = None;

        if preserve_view {
            let Some(path) = self.list.current().map(str::to_owned) else {
                return;
            };
            let Some(tmp) = Image::load(Path::new(&path), tw, th) else {
                return;
            };
            self.img = Some(tmp);
            loaded_path = Some(path);
        } else {
            self.img = None;
            self.next_anim_ms = 0;
            self.refine_at_ms = 0;
            while !self.list.items.is_empty() {
                if self.list.cur >= self.list.items.len() {
                    self.list.cur = self.list.items.len() - 1;
                }
                let path = self.list.items[self.list.cur].clone();
                if let Some(img) = Image::load(Path::new(&path), tw, th) {
                    self.view.rotation = 0.0;
                    self.view.flip_h = false;
                    self.view.flip_v = false;
                    self.view.reset(Some(&img), tw, th);
                    self.img = Some(img);
                    self.slideshow_start_ms = now_ms();
                    loaded_path = Some(path);
                    break;
                }
                eprintln!("kimv: failed to load '{path}'");
                if !self.list.remove_index(self.list.cur) {
                    break;
                }
            }
        }

        self.watch_file(loaded_path.as_deref());
        if loaded_path.is_some()
            && let Some(ref img) = self.img
        {
            self.next_anim_ms = if img.is_animated && img.playing {
                now_ms().saturating_add(img.frame_delay_ms as i64)
            } else {
                0
            };
        }
        self.mark_dirty();
        self.queue_title_update();
    }

    fn commit_opened_list(&mut self, dr: FileList) {
        let added = dr.items.len();
        if added == 0 {
            return;
        }
        if added == 1 && self.cfg.browse_directory {
            self.list.clear();
            self.list
                .add_with_siblings(&dr.items[0], self.cfg.recursive);
        } else {
            let first = self.list.items.len();
            for p in &dr.items {
                self.list.add_path(p, false);
            }
            if self.list.items.len() > first {
                self.list.cur = first;
            }
        }
        self.load_current_image(false);
    }

    fn open_uri_list(&mut self, data: &[u8]) {
        let mut dr = FileList::new();
        dr.add_uri_list(data, self.cfg.recursive);
        self.commit_opened_list(dr);
    }

    fn open_path_list(&mut self, data: &str) {
        if data.is_empty() {
            return;
        }
        let mut dr = FileList::new();
        for line in data.lines() {
            if !line.is_empty() && line.len() < 4096 && line != "-" {
                dr.add_path(line, self.cfg.recursive);
            }
        }
        self.commit_opened_list(dr);
    }

    fn open_quoted_args(&mut self, q: &str, rec: bool) {
        let prev = self.list.items.len();
        let bytes = q.as_bytes();
        let mut i = 0usize;
        while i < bytes.len() {
            while i < bytes.len() && bytes[i].is_ascii_whitespace() {
                i += 1;
            }
            if i >= bytes.len() {
                break;
            }
            let mut tok = String::new();
            let mut qc = 0u8;
            let mut quoted = false;
            while i < bytes.len() && (qc != 0 || !bytes[i].is_ascii_whitespace()) {
                let b = bytes[i];
                if qc == 0 && (b == b'\'' || b == b'"') {
                    qc = b;
                    quoted = true;
                    i += 1;
                    continue;
                }
                if qc != 0 && b == qc {
                    qc = 0;
                    i += 1;
                    continue;
                }
                if qc != b'\'' && b == b'\\' && i + 1 < bytes.len() {
                    i += 1;
                }
                let ch = q[i..].chars().next().unwrap();
                tok.push(ch);
                i += ch.len_utf8();
            }
            if tok.is_empty() {
                continue;
            }
            if quoted {
                self.list.add_path(&tok, rec);
            } else {
                for p in expand_glob(&tok) {
                    self.list.add_path(&p, rec);
                }
            }
        }
        if prev == 0 && !self.list.items.is_empty() {
            self.load_current_image(false);
        } else {
            self.queue_title_update();
        }
    }

    fn run_command_line(&mut self, line: &str, depth: usize) {
        let mut cmds: Vec<String> = Vec::new();
        config::split_commands(line, |c| cmds.push(c.to_owned()));
        for c in cmds {
            self.exec_single_command(&c, depth);
            if !self.ctrl.running() {
                break;
            }
        }
    }

    fn exec_single_command(&mut self, raw: &str, depth: usize) {
        let trimmed = raw.trim();
        if trimmed.is_empty() {
            return;
        }
        let (verb, args) = match trimmed.find(char::is_whitespace) {
            Some(pos) => (&trimmed[..pos], trimmed[pos..].trim_start()),
            None => (trimmed, ""),
        };
        if depth < 2
            && let Some(al) = self.cfg.resolve_alias(verb).map(str::to_owned)
        {
            let expanded = if args.is_empty() {
                al
            } else {
                format!("{al} {args}")
            };
            self.run_command_line(&expanded, depth + 1);
            return;
        }

        let (win_w, win_h) = self.win_phys();
        let mut dirty = false;
        let mut title = false;

        match verb {
            "quit" => self.ctrl.quit(),
            "next" | "prev" => {
                let mut s = if args.is_empty() {
                    1i64
                } else {
                    parse_i64_prefix(args).unwrap_or(1)
                };
                if s == 0 {
                    s = 1;
                }
                if verb == "prev" {
                    s = s.saturating_neg();
                }
                if self.list.move_by(s) {
                    self.load_current_image(false);
                }
            }
            "goto" => {
                let idx = if args.is_empty() {
                    1i64
                } else {
                    parse_i64_prefix(args).unwrap_or(0)
                };
                if self.list.goto(idx) {
                    self.load_current_image(false);
                }
            }
            "pan" => {
                let mut it = args.split_whitespace();
                if let (Some(a), Some(b)) = (it.next(), it.next())
                    && let (Ok(dx), Ok(dy)) = (a.parse::<f64>(), b.parse::<f64>())
                    && dx.is_finite()
                    && dy.is_finite()
                {
                    self.view.pan(dx, dy);
                    self.view.clamp_pan(self.img.as_ref(), win_w, win_h);
                    dirty = true;
                }
            }
            "zoom" => {
                if args == "actual" {
                    self.view.scale = 1.0;
                    self.view.center();
                    if self.view.needs_fullres(self.img.as_ref())
                        && let (Some(img), Some(cur)) =
                            (self.img.as_mut(), self.list.current().map(str::to_owned))
                    {
                        img.upgrade_fullres(Path::new(&cur));
                    }
                    self.refine_at_ms = 0;
                    dirty = true;
                    title = true;
                } else {
                    let steps = if args.is_empty() {
                        Some(1.0)
                    } else {
                        parse_finite(args)
                    };
                    if let Some(d) = steps {
                        self.view
                            .zoom(d, win_w, win_h, win_w as f64 * 0.5, win_h as f64 * 0.5);
                        self.view.clamp_pan(self.img.as_ref(), win_w, win_h);
                        self.refine_at_ms = now_ms().saturating_add(120);
                        dirty = true;
                        title = true;
                    }
                }
            }
            "rotate" => {
                let mut it = args.split_whitespace();
                if let (Some(mode), Some(deg_s)) = (it.next(), it.next())
                    && (mode == "by" || mode == "to")
                    && let Ok(d) = deg_s.parse::<f64>()
                    && d.is_finite()
                {
                    let base = if mode == "by" {
                        self.view.rotation
                    } else {
                        0.0
                    };
                    self.view.rotation = (base + d) % 360.0;
                    self.view.reset(self.img.as_ref(), win_w, win_h);
                    dirty = true;
                    title = true;
                }
            }
            "flip" => match args {
                "horizontal" => {
                    self.view.flip_h = !self.view.flip_h;
                    dirty = true;
                }
                "vertical" => {
                    self.view.flip_v = !self.view.flip_v;
                    dirty = true;
                }
                _ => {}
            },
            "open" => {
                let (rec, rest) = if let Some(r) = args.strip_prefix("-r")
                    && (r.is_empty() || r.starts_with(char::is_whitespace))
                {
                    (true, r)
                } else {
                    (false, args)
                };
                self.open_quoted_args(rest, rec);
            }
            "open_dialog" => {
                if self.cfg.file_dialog && self.picker.pipe_fd < 0 {
                    self.pending_open_picker = true;
                }
            }
            "close" => {
                if args == "all" {
                    self.list.clear();
                    self.load_current_image(false);
                } else if !args.is_empty() && !self.list.items.is_empty() {
                    let idx = parse_i64_prefix(args).unwrap_or(0);
                    let target = if idx > 0 {
                        (idx as usize).checked_sub(1)
                    } else if idx < 0 {
                        let b = idx.unsigned_abs() as usize;
                        if b <= self.list.items.len() {
                            Some(self.list.items.len() - b)
                        } else {
                            None
                        }
                    } else {
                        None
                    };
                    if let Some(t) = target
                        && t < self.list.items.len()
                    {
                        let was_cur = t == self.list.cur;
                        self.list.remove_index(t);
                        if was_cur {
                            self.load_current_image(false);
                        } else {
                            title = true;
                        }
                    }
                } else if !self.list.items.is_empty() {
                    self.list.remove_index(self.list.cur);
                    self.load_current_image(false);
                }
            }
            "fullscreen" => self.pending_toggle_fs = true,
            "overlay" => {
                self.cfg.overlay.visible = !self.cfg.overlay.visible;
                dirty = true;
            }
            "center" => {
                self.view.center();
                dirty = true;
            }
            "reset" => {
                self.view.rotation = 0.0;
                self.view.flip_h = false;
                self.view.flip_v = false;
                self.view.reset(self.img.as_ref(), win_w, win_h);
                dirty = true;
                title = true;
            }
            "next_frame" => {
                if let Some(img) = self.img.as_mut()
                    && img.is_animated
                {
                    img.playing = false;
                    self.next_anim_ms = 0;
                    if img.next_frame() {
                        dirty = true;
                    }
                }
            }
            "toggle_playing" => {
                if let Some(img) = self.img.as_mut()
                    && img.is_animated
                {
                    img.playing = !img.playing;
                    self.next_anim_ms = if img.playing {
                        now_ms().saturating_add(img.frame_delay_ms as i64)
                    } else {
                        0
                    };
                }
            }
            "scaling" => {
                if args == "next" {
                    self.view.scaling = self.view.scaling.next();
                } else if let Some(m) = parse_scaling_mode(args) {
                    self.view.scaling = m;
                }
                self.view.reset(self.img.as_ref(), win_w, win_h);
                if self.view.needs_fullres(self.img.as_ref())
                    && let (Some(img), Some(cur)) =
                        (self.img.as_mut(), self.list.current().map(str::to_owned))
                {
                    img.upgrade_fullres(Path::new(&cur));
                }
                dirty = true;
                title = true;
            }
            "upscaling" => {
                if args == "next" {
                    self.view.upscaling = self.view.upscaling.next();
                } else if let Some(m) = parse_upscaling_mode(args) {
                    self.view.upscaling = m;
                }
                dirty = true;
            }
            "slideshow" => {
                if let Some(d) = parse_finite(args) {
                    let nv = if args.starts_with('+') || args.starts_with('-') {
                        self.slideshow_duration + d
                    } else {
                        d
                    };
                    self.slideshow_duration = nv.clamp(0.0, 86400.0);
                    self.slideshow_start_ms = now_ms();
                    dirty = true;
                    title = true;
                }
            }
            "background" => {
                if let Some((checks, rgb)) = parse_bg(args) {
                    self.view.bg_checks = checks;
                    if !checks {
                        self.view.bg_rgb = rgb;
                    }
                    dirty = true;
                }
            }
            "bind" => {
                if let Some(pos) = args.find(char::is_whitespace) {
                    let k = &args[..pos];
                    let v = args[pos..].trim_start();
                    if !k.is_empty() && !v.is_empty() {
                        self.cfg.set_bind(k, v);
                    }
                }
            }
            "exec" if !args.is_empty() => {
                let envs = {
                    let vars = self.make_vars();
                    config::env_pairs(&vars)
                };
                if let Ok(child) = Command::new("/bin/sh")
                    .arg("-c")
                    .arg(args)
                    .envs(envs)
                    .spawn()
                {
                    self.children.push(child);
                }
            }
            _ => {}
        }

        if dirty {
            self.mark_dirty();
        }
        if title {
            self.queue_title_update();
        }
    }

    fn cmd_reset(&mut self, on: bool) {
        self.cmd_mode = on;
        self.cmd_buf.clear();
        self.cmd_cursor = 0;
        self.mark_dirty();
    }

    fn handle_key(&mut self, sym: u32, utf32: u32, mods: u32) {
        let ctrl = (mods & MOD_CTRL) != 0;
        let alt = (mods & MOD_ALT) != 0;
        let shift = (mods & MOD_SHIFT) != 0;

        if self.cmd_mode {
            if sym == KEY_ESCAPE || (ctrl && (sym == b'c' as u32 || sym == b'g' as u32)) {
                self.cmd_reset(false);
                return;
            }
            if sym == KEY_RETURN || sym == KEY_KP_ENTER {
                let cmd = self.cmd_buf.clone();
                self.cmd_reset(false);
                if !cmd.is_empty() {
                    self.run_command_line(&cmd, 0);
                }
                return;
            }
            if sym == KEY_BACKSPACE && self.cmd_cursor > 0 {
                self.cmd_cursor -= 1;
                self.cmd_buf.remove(self.cmd_cursor);
                self.mark_dirty();
            } else if matches!(sym, KEY_LEFT | KEY_RIGHT | KEY_HOME | KEY_END) {
                self.cmd_cursor = match sym {
                    KEY_HOME => 0,
                    KEY_END => self.cmd_buf.len(),
                    KEY_LEFT => self.cmd_cursor.saturating_sub(1),
                    _ => (self.cmd_cursor + 1).min(self.cmd_buf.len()),
                };
                self.mark_dirty();
            } else if !ctrl
                && !alt
                && (0x20..=0x7E).contains(&utf32)
                && self.cmd_buf.len() < 511
                && let Some(ch) = char::from_u32(utf32)
            {
                self.cmd_buf.insert(self.cmd_cursor, ch);
                self.cmd_cursor += 1;
                self.mark_dirty();
            }
            return;
        }

        if !ctrl && !alt && (sym == b':' as u32 || utf32 == b':' as u32) {
            self.key_seq.clear();
            self.cmd_reset(true);
            return;
        }
        if sym == KEY_ESCAPE {
            self.key_seq.clear();
            return;
        }
        let Some(tok) = format_key(sym, ctrl, alt, shift) else {
            return;
        };
        let had_prefix = !self.key_seq.is_empty();
        if self.key_seq.len() + tok.len() >= 127 {
            self.key_seq.clear();
        }
        self.key_seq.push_str(&tok);
        let (res, cmd) = {
            let (r, c) = self.cfg.match_key(&self.key_seq);
            (r, c.map(str::to_owned))
        };
        match res {
            KeyMatch::Exact => {
                self.key_seq.clear();
                if let Some(c) = cmd {
                    self.run_command_line(&c, 0);
                }
            }
            KeyMatch::None => {
                self.key_seq.clear();
                if had_prefix {
                    let (r2, c2) = {
                        let (r, c) = self.cfg.match_key(&tok);
                        (r, c.map(str::to_owned))
                    };
                    match r2 {
                        KeyMatch::Exact => {
                            if let Some(c) = c2 {
                                self.run_command_line(&c, 0);
                            }
                        }
                        KeyMatch::Prefix => {
                            self.key_seq.push_str(&tok);
                        }
                        KeyMatch::None => {}
                    }
                }
            }
            KeyMatch::Prefix => {}
        }
    }

    fn handle_pointer_drag(&mut self, dx: f64, dy: f64) {
        let (w, h) = self.win_phys();
        self.view.pan(dx, dy);
        self.view.clamp_pan(self.img.as_ref(), w, h);
        self.mark_dirty();
    }

    fn handle_scroll(&mut self, delta_y: f64, px: f64, py: f64) {
        let d = (-delta_y).clamp(-1.5, 1.5);
        if d == 0.0 {
            return;
        }
        let (w, h) = self.win_phys();
        self.view.zoom(d, w, h, px, py);
        self.view.clamp_pan(self.img.as_ref(), w, h);
        self.refine_at_ms = now_ms().saturating_add(120);
        self.mark_dirty();
    }

    fn handle_resize(&mut self, pw: i32, ph: i32, s120: i32) {
        self.cached_phys_w = pw;
        self.cached_phys_h = ph;
        let afs = if s120 >= 180 { 2 } else { 1 };
        self.cfg.overlay.font_scale = afs.max(self.base_font_scale);
        if self.img.is_some() {
            self.view.reset(self.img.as_ref(), pw, ph);
            if self.view.needs_fullres(self.img.as_ref())
                && let (Some(img), Some(cur)) =
                    (self.img.as_mut(), self.list.current().map(str::to_owned))
            {
                img.upgrade_fullres(Path::new(&cur));
            }
        }
        self.mark_dirty();
        self.queue_title_update();
    }

    fn reap_children(&mut self) {
        self.children
            .retain_mut(|ch| matches!(ch.try_wait(), Ok(None)));
    }

    fn flush_wl_actions(&mut self, wl: &mut WlWindow) {
        if self.pending_toggle_fs {
            self.pending_toggle_fs = false;
            wl.toggle_fullscreen();
        }
        if let Some(title) = self.pending_title.take() {
            wl.set_title(&title);
        }
        if self.pending_unexport_toplevel {
            self.pending_unexport_toplevel = false;
            wl.unexport_toplevel();
        }
        if self.pending_open_picker {
            self.pending_open_picker = false;
            if self.cfg.file_dialog && self.picker.pipe_fd < 0 {
                let dir = self.list.current().map(|cur| match cur.rfind('/') {
                    Some(0) => "/".to_owned(),
                    Some(pos) => cur[..pos].to_owned(),
                    None => ".".to_owned(),
                });
                let parent_win = if self.cfg.file_dialog_floating {
                    wl.export_toplevel()
                } else {
                    None
                };
                let opts = PickerOpts {
                    title: Some("Open Image"),
                    initial_dir: dir.as_deref(),
                    parent_win: parent_win.as_deref(),
                    directory: false,
                    multiple: true,
                    modal: self.cfg.file_dialog_floating,
                    image_filter: true,
                };
                if !self.picker.open(&opts) {
                    wl.unexport_toplevel();
                }
            }
        }
    }

    #[allow(clippy::too_many_arguments)]
    fn update_bar(
        &mut self,
        wl: &mut WlWindow,
        idx: usize,
        vis: bool,
        lw: i32,
        pw: i32,
        y_log: i32,
        ph: i32,
        lh: i32,
        fs: i32,
        txt: &str,
        cur: i32,
        st: &OverlayStyle,
    ) {
        if !vis || txt.is_empty() || pw <= 0 || ph <= 0 || lh <= 0 {
            wl.sub_hide_overlay(idx);
            self.bar_keys[idx] = None;
            return;
        }
        let key = BarKey {
            lw,
            lh,
            pw,
            ph,
            y: y_log,
            cur,
            fs,
            fg: st.text_rgb,
            bg: st.bg_rgb,
            fga: st.text_alpha,
            bga: st.bg_alpha,
            text: txt.to_owned(),
        };
        if wl.sub_overlay_attached(idx) && self.bar_keys[idx].as_ref() == Some(&key) {
            return;
        }
        let Some((px, _stride)) = wl.sub_begin_overlay(idx, pw, ph) else {
            return;
        };
        font::draw_bar(px, pw, ph, 0, fs, txt, cur, key.fg, key.fga, key.bg, key.bga);
        if wl.sub_commit_overlay(idx, 0, y_log, lw, lh) {
            self.bar_keys[idx] = Some(key);
        }
    }

    fn redraw(&mut self, wl: &mut WlWindow) {
        if !wl.is_configured() {
            return;
        }
        let ov_txt = if self.cfg.overlay.visible {
            let vars = self.make_vars();
            config::expand_vars(&self.cfg.overlay_text, &vars)
        } else {
            String::new()
        };
        let cmd_txt = if self.cmd_mode {
            format!(":{}", self.cmd_buf)
        } else {
            String::new()
        };

        let (pw, _ph, s120, _) = wl.get_size();
        let (lw, lh) = wl.logical_size();
        if lw <= 0 || lh <= 0 {
            return;
        }

        let vp = self.view.calc_viewport(self.img.as_ref(), lw, lh, s120);
        if !wl.has_subsurface() || vp.needs_cpu {
            let Some((px, cw, ch, _stride)) = wl.sub_begin_cpu() else {
                return;
            };
            render_frame(
                px,
                cw,
                ch,
                self.img.as_ref(),
                &self.view,
                Some(&self.cfg.overlay),
                if ov_txt.is_empty() {
                    None
                } else {
                    Some(ov_txt.as_str())
                },
                self.cmd_mode,
                if self.cmd_mode {
                    Some(cmd_txt.as_str())
                } else {
                    None
                },
                (self.cmd_cursor + 1) as i32,
            );
            self.bar_keys = [None, None];
            wl.sub_end_cpu();
            return;
        }

        if !wl.sub_set_bg(self.view.bg_checks, self.view.bg_rgb) {
            return;
        }

        let fs = self.cfg.overlay.font_scale.clamp(1, 16);
        let bph = FONT_H * fs + 8 * fs;
        let denom = if s120 > 0 { s120 } else { 120 };
        let blh = ((bph * 120 + denom / 2) / denom).clamp(1, lh);
        let ovy = if self.cfg.overlay.position_bottom {
            (lh - blh - if self.cmd_mode { blh } else { 0 }).max(0)
        } else {
            0
        };
        let ov_style = self.cfg.overlay;
        let cmd_style = OverlayStyle {
            visible: true,
            position_bottom: true,
            text_rgb: 0x00FF_FFFF,
            bg_rgb: 0x0000_0000,
            text_alpha: 0xFF,
            bg_alpha: 0xE0,
            font_scale: fs,
        };
        self.update_bar(
            wl,
            0,
            ov_style.visible && !ov_txt.is_empty(),
            lw,
            pw,
            ovy,
            bph,
            blh,
            fs,
            &ov_txt,
            -1,
            &ov_style,
        );
        self.update_bar(
            wl,
            1,
            self.cmd_mode,
            lw,
            pw,
            lh - blh,
            bph,
            blh,
            fs,
            &cmd_txt,
            (self.cmd_cursor + 1) as i32,
            &cmd_style,
        );

        match &self.img {
            None => {
                wl.sub_present(&WlContent::default());
            }
            Some(img) if !vp.visible => {
                let c = WlContent {
                    gen_id: img.gen_id,
                    visible: false,
                    ..WlContent::default()
                };
                wl.sub_present(&c);
            }
            Some(img) => {
                let c = WlContent {
                    gen_id: img.gen_id,
                    shm_fd: img.shm_fd(),
                    pixels: Some(img.pixels_u32()),
                    bytes: img.shm_bytes(),
                    buf_w: img.w,
                    buf_h: img.h,
                    fmt: img.fmt,
                    wl_transform: vp.wl_transform,
                    src_x: vp.src_x,
                    src_y: vp.src_y,
                    src_w: vp.src_w,
                    src_h: vp.src_h,
                    dst_x: vp.dst_x,
                    dst_y: vp.dst_y,
                    dst_w: vp.dst_w,
                    dst_h: vp.dst_h,
                    visible: true,
                };
                wl.sub_present(&c);
            }
        }
    }
}

fn parse_finite(s: &str) -> Option<f64> {
    let tok = s.split_whitespace().next()?;
    let d = tok.parse::<f64>().ok()?;
    if d.is_finite() { Some(d) } else { None }
}

fn parse_i64_prefix(s: &str) -> Option<i64> {
    let tok = s.split_whitespace().next()?;
    tok.parse::<i64>().ok()
}

fn parse_dim_arg(s: &str) -> Option<i32> {
    let v = s.trim().parse::<i64>().ok()?;
    if v > 0 {
        Some(v.min(16384) as i32)
    } else {
        None
    }
}

fn print_help() {
    println!(
        "kimv {KIMV_VERSION} - fast, low-RAM native Wayland image viewer\n\
         Usage: kimv [options] [paths...]\n  \
         -h|-v Help/version  -b <bg> Hex/'checks'  -c <cmd> Startup cmd  -d|-f|-l Overlay/FS/list\n  \
         -i <id> app_id  -n <path|idx> Start  -r|-x Rec/no-loop  -s <m> Scale  -t <s> Slideshow\n  \
         -u <m> Upscale  -w <t> Title  -W <w> -H <h> Size"
    );
}

enum CliOutcome {
    Exit(ExitCode),
    Run {
        init_cmds: Vec<String>,
        start_select: Option<String>,
        paths: Vec<String>,
    },
}

fn parse_cli(cfg: &mut Config) -> CliOutcome {
    let args: Vec<String> = std::env::args().skip(1).collect();
    let mut init_cmds = Vec::new();
    let mut start_select = None;
    let mut paths = Vec::new();
    let mut i = 0usize;
    let mut positional_only = false;

    while i < args.len() {
        let arg = &args[i];
        if positional_only || !arg.starts_with('-') || arg == "-" {
            paths.push(arg.clone());
            i += 1;
            continue;
        }
        if arg == "--" {
            positional_only = true;
            i += 1;
            continue;
        }

        let chars: Vec<char> = arg[1..].chars().collect();
        let mut ci = 0usize;
        while ci < chars.len() {
            let opt = chars[ci];
            ci += 1;
            let takes_val = matches!(
                opt,
                'b' | 'c' | 'i' | 'n' | 's' | 't' | 'u' | 'w' | 'W' | 'H'
            );
            let val: Option<String> = if takes_val {
                if ci < chars.len() {
                    let rest: String = chars[ci..].iter().collect();
                    ci = chars.len();
                    Some(rest)
                } else if i + 1 < args.len() {
                    i += 1;
                    Some(args[i].clone())
                } else {
                    print_help();
                    return CliOutcome::Exit(ExitCode::FAILURE);
                }
            } else {
                None
            };

            match opt {
                'h' => {
                    print_help();
                    return CliOutcome::Exit(ExitCode::SUCCESS);
                }
                'v' => {
                    println!("kimv {KIMV_VERSION}");
                    return CliOutcome::Exit(ExitCode::SUCCESS);
                }
                'b' => {
                    if let Some((checks, rgb)) = parse_bg(val.as_deref().unwrap_or("")) {
                        cfg.bg_checks = checks;
                        if !checks {
                            cfg.bg_rgb = rgb;
                        }
                    }
                }
                'c' => {
                    if init_cmds.len() < 32
                        && let Some(c) = val
                    {
                        init_cmds.push(c);
                    }
                }
                'd' => cfg.overlay.visible = true,
                'f' => cfg.fullscreen = true,
                'l' => cfg.list_files_at_exit = true,
                'r' => cfg.recursive = true,
                'x' => cfg.loop_input = false,
                'i' => {
                    if let Some(id) = val {
                        cfg.app_id = id;
                    }
                }
                'n' => start_select = val,
                's' => {
                    if let Some(m) = parse_scaling_mode(val.as_deref().unwrap_or("")) {
                        cfg.scaling = m;
                    }
                }
                't' => {
                    if let Some(d) = parse_finite(val.as_deref().unwrap_or(""))
                        && d >= 0.0
                    {
                        cfg.slideshow_duration = d.min(86400.0);
                    }
                }
                'u' => {
                    if let Some(m) = parse_upscaling_mode(val.as_deref().unwrap_or("")) {
                        cfg.upscaling = m;
                    }
                }
                'w' => {
                    if let Some(t) = val {
                        cfg.title_text = t;
                    }
                }
                'W' => {
                    if let Some(w) = parse_dim_arg(val.as_deref().unwrap_or("")) {
                        cfg.width = w;
                    }
                }
                'H' => {
                    if let Some(h) = parse_dim_arg(val.as_deref().unwrap_or("")) {
                        cfg.height = h;
                    }
                }
                _ => {
                    print_help();
                    return CliOutcome::Exit(ExitCode::FAILURE);
                }
            }
        }
        i += 1;
    }

    CliOutcome::Run {
        init_cmds,
        start_select,
        paths,
    }
}

fn sync_loop_resources(ev: &mut EventLoop, app_rc: &Rc<RefCell<App>>, wl_rc: &Rc<RefCell<WlWindow>>) {
    {
        let mut a = app_rc.borrow_mut();
        a.flush_wl_actions(&mut wl_rc.borrow_mut());
    }

    let now = now_ms();
    let (
        old_picker,
        cur_picker,
        old_clients,
        cur_clients,
        old_refine_tid,
        old_refine_at,
        refine_at,
        old_anim_tid,
        old_anim_at,
        anim_at,
        old_ss_tid,
        old_ss_at,
        ss_at,
    ) = {
        let a = app_rc.borrow();
        let mut cur_c = [-1 as RawFd; IPC_MAX_CLIENTS];
        for (i, c) in a.ipc.clients.iter().enumerate() {
            cur_c[i] = c.fd;
        }
        let anim_due = match &a.img {
            Some(img) if img.is_animated && img.playing && a.next_anim_ms > 0 => a.next_anim_ms,
            _ => 0,
        };
        let ss_due = if a.slideshow_duration > 0.0 && a.list.items.len() > 1 {
            a.slideshow_start_ms
                .saturating_add((a.slideshow_duration * 1000.0) as i64)
        } else {
            0
        };
        (
            a.watched_picker_fd,
            a.picker.pipe_fd,
            a.watched_ipc_clients,
            cur_c,
            a.refine_timer_id,
            a.scheduled_refine_at,
            a.refine_at_ms,
            a.anim_timer_id,
            a.scheduled_anim_at,
            anim_due,
            a.slideshow_timer_id,
            a.scheduled_ss_at,
            ss_due,
        )
    };

    if old_picker != cur_picker {
        if old_picker >= 0 {
            ev.unwatch_fd(old_picker);
        }
        if cur_picker >= 0 {
            let app_p = app_rc.clone();
            ev.watch_fd(
                cur_picker,
                POLLIN,
                Box::new(move |_fd, _rev| {
                    let mut out = String::new();
                    let mut a = app_p.borrow_mut();
                    if a.picker.poll(&mut out) {
                        a.pending_unexport_toplevel = true;
                        if !out.is_empty() {
                            a.open_path_list(&out);
                        }
                    }
                }),
            );
        }
        app_rc.borrow_mut().watched_picker_fd = cur_picker;
    }

    for i in 0..IPC_MAX_CLIENTS {
        if old_clients[i] != cur_clients[i] {
            if old_clients[i] >= 0 {
                ev.unwatch_fd(old_clients[i]);
            }
            if cur_clients[i] >= 0 {
                let app_c = app_rc.clone();
                ev.watch_fd(
                    cur_clients[i],
                    POLLIN,
                    Box::new(move |_fd, _rev| {
                        let mut lines: Vec<String> = Vec::new();
                        {
                            let mut a = app_c.borrow_mut();
                            a.ipc.read_client(i, |line| lines.push(line.to_owned()));
                        }
                        let mut a = app_c.borrow_mut();
                        for line in lines {
                            a.run_command_line(&line, 0);
                        }
                    }),
                );
            }
            app_rc.borrow_mut().watched_ipc_clients[i] = cur_clients[i];
        }
    }

    if old_refine_at != refine_at {
        if old_refine_tid > 0 {
            ev.cancel_timer(old_refine_tid);
        }
        let tid = if refine_at > 0 {
            let delay = (refine_at - now).max(0);
            let app_t = app_rc.clone();
            ev.add_timer(
                delay,
                0,
                Box::new(move |_| {
                    let mut a = app_t.borrow_mut();
                    a.refine_timer_id = -1;
                    a.scheduled_refine_at = 0;
                    if a.refine_at_ms > 0 && now_ms() >= a.refine_at_ms {
                        a.refine_at_ms = 0;
                        let cur = a.list.current().map(str::to_owned);
                        if a.view.needs_fullres(a.img.as_ref())
                            && let (Some(img), Some(cur)) = (a.img.as_mut(), cur)
                        {
                            img.upgrade_fullres(Path::new(&cur));
                            a.mark_dirty();
                        }
                        a.queue_title_update();
                    }
                }),
            )
        } else {
            -1
        };
        let mut a = app_rc.borrow_mut();
        a.refine_timer_id = tid;
        a.scheduled_refine_at = refine_at;
    }

    if old_anim_at != anim_at {
        if old_anim_tid > 0 {
            ev.cancel_timer(old_anim_tid);
        }
        let tid = if anim_at > 0 {
            let delay = (anim_at - now).max(0);
            let app_t = app_rc.clone();
            ev.add_timer(
                delay,
                0,
                Box::new(move |_| {
                    let mut a = app_t.borrow_mut();
                    a.anim_timer_id = -1;
                    a.scheduled_anim_at = 0;
                    let tnow = now_ms();
                    if a.next_anim_ms > 0 && tnow >= a.next_anim_ms {
                        let mut next_due = 0i64;
                        let mut advanced = false;
                        if let Some(img) = a.img.as_mut()
                            && img.is_animated
                            && img.playing
                        {
                            advanced = img.next_frame();
                            next_due = tnow.saturating_add(img.frame_delay_ms as i64);
                        }
                        a.next_anim_ms = next_due;
                        if advanced {
                            a.mark_dirty();
                        }
                    }
                }),
            )
        } else {
            -1
        };
        let mut a = app_rc.borrow_mut();
        a.anim_timer_id = tid;
        a.scheduled_anim_at = anim_at;
    }

    if old_ss_at != ss_at {
        if old_ss_tid > 0 {
            ev.cancel_timer(old_ss_tid);
        }
        let tid = if ss_at > 0 {
            let delay = (ss_at - now).max(0);
            let app_t = app_rc.clone();
            ev.add_timer(
                delay,
                0,
                Box::new(move |_| {
                    let mut a = app_t.borrow_mut();
                    a.slideshow_timer_id = -1;
                    a.scheduled_ss_at = 0;
                    let tnow = now_ms();
                    if a.slideshow_duration > 0.0 && a.list.items.len() > 1 {
                        let due = a
                            .slideshow_start_ms
                            .saturating_add((a.slideshow_duration * 1000.0) as i64);
                        if tnow >= due {
                            if a.list.move_by(1) {
                                a.load_current_image(false);
                            } else {
                                a.slideshow_start_ms = tnow;
                            }
                        }
                    }
                }),
            )
        } else {
            -1
        };
        let mut a = app_rc.borrow_mut();
        a.slideshow_timer_id = tid;
        a.scheduled_ss_at = ss_at;
    }
}

fn main() -> ExitCode {
    let mut cfg = Config::new();
    cfg.load_default_files();

    let (init_cmds, start_select, paths) = match parse_cli(&mut cfg) {
        CliOutcome::Exit(code) => return code,
        CliOutcome::Run {
            init_cmds,
            start_select,
            paths,
        } => (init_cmds, start_select, paths),
    };

    let mut list = FileList::new();
    list.loop_input = cfg.loop_input;
    let view = View {
        scale: 1.0,
        scaling: cfg.scaling,
        upscaling: cfg.upscaling,
        bg_checks: cfg.bg_checks,
        bg_rgb: cfg.bg_rgb,
        init_pan_x: cfg.init_pan_x,
        init_pan_y: cfg.init_pan_y,
        ..View::default()
    };

    if paths.len() == 1 && cfg.browse_directory && start_select.is_none() {
        list.add_with_siblings(&paths[0], cfg.recursive);
    } else {
        for p in &paths {
            list.add_path(p, cfg.recursive);
        }
    }
    if paths.is_empty() && !std::io::stdin().is_terminal() {
        list.add_stdin();
    }
    if let Some(ref spec) = start_select {
        list.select_spec(spec);
    }

    let ctrl = LoopControl::new();
    let app = Rc::new(RefCell::new(App::new(cfg, list, view, ctrl.clone())));

    let wcfg = {
        let a = app.borrow();
        WlConfig {
            app_id: if a.cfg.app_id.is_empty() {
                "kimv".to_owned()
            } else {
                a.cfg.app_id.clone()
            },
            title: "kimv".to_owned(),
            init_w: a.cfg.width,
            init_h: a.cfg.height,
            fullscreen: a.cfg.fullscreen,
            enable_dnd: a.cfg.drag_and_drop,
            subsurface_mode: true,
            ..WlConfig::default()
        }
    };

    let cbs = WlCallbacks {
        on_key: Some({
            let app = app.clone();
            Box::new(move |sym, utf32, mods, _utf8| {
                app.borrow_mut().handle_key(sym, utf32, mods);
            })
        }),
        on_pointer_drag: Some({
            let app = app.clone();
            Box::new(move |dx, dy| {
                app.borrow_mut().handle_pointer_drag(dx, dy);
            })
        }),
        on_scroll: Some({
            let app = app.clone();
            Box::new(move |dy, px, py| {
                app.borrow_mut().handle_scroll(dy, px, py);
            })
        }),
        on_drop: Some({
            let app = app.clone();
            Box::new(move |data| {
                let mut a = app.borrow_mut();
                if a.cfg.drag_and_drop {
                    a.open_uri_list(data);
                }
            })
        }),
        on_resize: Some({
            let app = app.clone();
            Box::new(move |pw, ph, s120, _ui_scale| {
                app.borrow_mut().handle_resize(pw, ph, s120);
            })
        }),
        on_close: Some({
            let ctrl = ctrl.clone();
            Box::new(move || ctrl.quit())
        }),
        ..WlCallbacks::default()
    };

    let Some(wl) = WlWindow::create(&wcfg, cbs) else {
        return ExitCode::FAILURE;
    };
    let (init_pw, init_ph, _, _) = wl.get_size();
    {
        let mut a = app.borrow_mut();
        if init_pw > 0 && init_ph > 0 {
            a.cached_phys_w = init_pw;
            a.cached_phys_h = init_ph;
        }
        if let Some(spath) = socket_path("kimv", true) {
            a.ipc.init(&spath);
        }
        if !a.list.items.is_empty() {
            a.load_current_image(false);
        } else {
            a.mark_dirty();
        }
        for cmd in &init_cmds {
            if !ctrl.running() {
                break;
            }
            a.run_command_line(cmd, 0);
        }
    }

    let wl = Rc::new(RefCell::new(wl));
    let mut ev_loop = EventLoop::with_shared(Some(wl.clone()), ctrl);

    let watch_fd = app.borrow().watch.fd();
    if watch_fd >= 0 {
        let app_w = app.clone();
        ev_loop.watch_fd(
            watch_fd,
            POLLIN,
            Box::new(move |_fd, _rev| {
                let mut a = app_w.borrow_mut();
                if a.watch.drain() && a.img.is_some() {
                    a.load_current_image(true);
                }
            }),
        );
    }

    let ipc_fd = app.borrow().ipc.listen_fd;
    if ipc_fd >= 0 {
        let app_i = app.clone();
        ev_loop.watch_fd(
            ipc_fd,
            POLLIN,
            Box::new(move |_fd, _rev| {
                app_i.borrow_mut().ipc.accept();
            }),
        );
    }

    ev_loop.set_sigchld(Some({
        let app_ch = app.clone();
        Box::new(move || app_ch.borrow_mut().reap_children())
    }));

    ev_loop.set_render_cb({
        let app_r = app.clone();
        let wl_r = wl.clone();
        Box::new(move || {
            app_r.borrow_mut().redraw(&mut wl_r.borrow_mut());
        })
    });

    ev_loop.set_before_poll_cb({
        let app_s = app.clone();
        let wl_s = wl.clone();
        Box::new(move |ev| {
            sync_loop_resources(ev, &app_s, &wl_s);
        })
    });

    ev_loop.run();

    let mut a = app.borrow_mut();
    if a.cfg.list_files_at_exit {
        a.list.print_all();
    }
    a.picker.cancel();
    a.ipc.close();
    a.reap_children();
    ExitCode::SUCCESS
}
